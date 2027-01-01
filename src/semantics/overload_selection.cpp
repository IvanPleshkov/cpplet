// Overload resolution: the function that an unevaluated operand, a call of an object, a deduced class or
// a user-defined conversion selects, and the errors of such expressions.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/bind_capture_types.h"
#include "semantics/overload_internal.h"
#include "semantics/instantiate_internal.h"

// See overload.h.
NodePtr type_of_named_specialization(const Node& tid, const Declaration* head, SymbolTable& st) {
    using namespace w73_over_over;
    if (tid.kind != NodeKind::TemplateId || !head || !head->template_decl_node || !is_function_like(head))
        return nullptr;
    // `&C::f<int>` points to a member, and that takes the function found.
    const Scope* in = head->owning_scope;
    while (in && in->kind == ScopeKind::TemplateParams) in = in->parent;
    if (in && in->kind == ScopeKind::Class && !head->is_static_member) return nullptr;
    const Node* const explicit_args = explicit_template_args_of(tid);
    if (!explicit_args || tree_has_dependent_name_ref(*explicit_args)) return nullptr;
    NodePtr type;
    return deduce_from_target(*head, explicit_args, nullptr, st, nullptr, nullptr,
                              /*allow_deducible_pack=*/false, &type) ? std::move(type) : nullptr;
}

// See overload.h.
bool names_overload_set(const Node& e, SymbolTable& st, const Scope* scope, bool* with_template,
                        std::vector<const Declaration*>* functions) {
    const Node* const x = w73_over_over::function_name_operand(const_cast<Node&>(e));
    const Node* const name = x && x->kind == NodeKind::TemplateId ? x->children[0].get() : x;
    LookupRequest req;
    if (name) req.path = callee_path(*name, st);
    if (req.path.empty()) return false;
    req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    apply_global_qualifier(st, *name, req);
    const LookupResult found = lookup_declared_before(st, req, name->tu_order);
    if (with_template) *with_template = std::any_of(found.candidates.begin(), found.candidates.end(),
                                                    [](const Declaration* d) { return d && d->is_template; });
    if (functions) functions->assign(found.candidates.begin(), found.candidates.end());
    return found.is_function_only();
}

static const Declaration* object_call_template_winner(
        const PickResult& pick, const Declaration* outer, SymbolTable& st,
        const InstanceRegistry& registry);

namespace overload_internal {

// #2031 — does `n` still name a template parameter, or wait for a
// deduction (`auto` / `decltype`)? Then no type answers without
// materialising the specialisation.
bool return_needs_deduction(const Node& n) {
    if (n.is_dependent) return true;
    if (n.kind == NodeKind::BuiltinType && n.keyword_id == KeywordId::Auto) {
        return true;
    }
    if (n.kind == NodeKind::DecltypeExpr)   // `decltype(nullptr)` is a type
        return n.children.size() != 1 || !n.children[0]
            || ast_helpers::peel_parens(n.children[0].get())->kind != NodeKind::NullPtrLit;
    for (const auto& c : n.children) {
        if (c && return_needs_deduction(*c)) return true;
    }
    return false;
}

// `in_answer`: `n` is a part of the type of a `decltype`, `Box<decltype(t)>` for `decltype(Box<decltype(t)>(t))`; what stands
// for that one may hold it again.
static void name_decltypes(NodePtr& n, SymbolTable& st, const Scope* scope, bool in_answer) {
    if (!n) return;
    if (n->kind == NodeKind::DecltypeExpr) {
        if (tree_has_dependent_name_ref(*n)) return;
        NodePtr type = infer_decltype_type(*n, st, scope, st.instance_registry());
        if (!type) return;
        n = std::move(type);
        if (in_answer || n->kind == NodeKind::DecltypeExpr) return;
        in_answer = true;
    }
    for (NodePtr& c : n->children) name_decltypes(c, st, scope, in_answer);
}

void name_decltypes(NodePtr& n, SymbolTable& st, const Scope* scope) { name_decltypes(n, st, scope, false); }

void name_types_of_condition(NodePtr& condition, SymbolTable& st, const Scope* scope, bool own_parameters) {
    if (own_parameters) name_decltypes(condition, st, scope);
    reduce_alias_types_deep(condition, st);
    if (semantics::deduce_classes_in(st, *condition, scope)) reduce_alias_types_deep(condition, st);
}

namespace {

bool every_name_resolved(const Node& n) {
    if (n.is_dependent || (n.kind == NodeKind::NameRef && !n.resolved_decl)) return false;
    return std::all_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return !c || every_name_resolved(*c); });
}

// The template arguments `types` and `packs` with the types that a `decltype` in them denotes: of
// the call `dv<decltype(1 + 1)>()`. The copies are kept in `storage`.
void denote_arguments(SubstitutionMap& types, SubstitutionPackMap& packs, SymbolTable& st, const Scope* scope,
                      std::vector<NodePtr>& storage) {
    const auto reduce = [&](auto&& self, NodePtr& n) -> void {
        if (!n) return;
        if (n->kind == NodeKind::DecltypeExpr) {
            if (NodePtr type = every_name_resolved(*n) ? infer_decltype_type(*n, st, scope) : nullptr;
                type && !return_needs_deduction(*type)) n = std::move(type);
            return;
        }
        for (NodePtr& c : n->children) self(self, c);
    };
    const auto denote = [&](const Node*& argument) {
        if (!argument || !return_needs_deduction(*argument)) return;
        storage.push_back(deep_copy(*argument));
        reduce(reduce, storage.back());
        argument = storage.back().get();
    };
    for (auto& bound : types) denote(bound.second);
    for (auto& bound : packs)
        for (const Node*& argument : bound.second) denote(argument);
}

// #2031 — the return type of an unevaluated pick's winner: a concrete
// function's declared return type; a template's declared one when it
// names no template parameter, else that type with the ranker's OWN
// deduced bindings substituted (`template<class T> T* h(T*)` for
// `h("x")` → `const char*`) — the substitution instantiation performs,
// on the return type alone. Nothing when a deduction is still needed
// afterwards (an `auto` / `decltype` return).
UnevaluatedPick unevaluated_pick_of(const PickResult& pick, SymbolTable& st,
                                    const Scope* scope,
                                    const std::vector<const Node*>& args,
                                    bool require_usable_parameters = false) {
    const auto& ti = st.target_info();
    UnevaluatedPick up;
    up.is_template = pick.template_decl != nullptr;
    up.decl = up.is_template ? pick.template_decl : pick.concrete;
    const Declaration* d = up.decl;
    if (!d || d->kind != DeclKind::Function || !d->ast_node) return up;
    // Selection, including deletion and parameter initialization, must be
    // usable even in an unevaluated operand. Do not instantiate any body.
    if (d->is_deleted) return {};
    if (require_usable_parameters && d->ast_node->children.size() > 2
        && d->ast_node->children[2]) {
        for (const auto& param : d->ast_node->children[2]->children)
            if (param && param->is_pack) return {};
    }
    for (std::size_t i = 0; require_usable_parameters && i < args.size(); ++i) {
        const Node* pt = ctor_param_type_at(*d, i);
        NodePtr substituted;
        if (pt && up.is_template) {
            auto sr = substitute(*pt, pick.template_mapping, ti);
            if (!sr.ok || !sr.tree) continue;
            substituted = std::move(sr.tree);
            pt = substituted.get();
        }
        pt = peel_type_alias_chain(pt, st, d->owning_scope, st.instance_registry());
        pt = ast_helpers::peel_cv(pt);
        if (!pt || !args[i]) return {};
        const bool reference_parameter = pt->kind == NodeKind::ReferenceType;
        NodePtr source = infer_type(*args[i], st, scope);
        if (!source) return {};
        const auto cat = arg_category(*args[i], source.get(), st, scope);
        // A reference binding does not construct or destroy an existing
        // object. A prvalue argument still owes its own initialization.
        if (reference_parameter && (cat == refbind::Category::LValue
            || cat == refbind::Category::XValue)) continue;
        const Node* object_type = reference_parameter ? source.get() : pt;
        const Declaration* target_class = class_decl_for_type(*object_type, st,
            reference_parameter ? scope : d->owning_scope, st.instance_registry());
        if (!target_class) {
            if (object_type->kind == NodeKind::BuiltinType && object_type->keyword_id != KeywordId::Auto)
                continue;
            if (object_type->kind == NodeKind::PointerType || object_type->kind == NodeKind::MemberPointerType)
                continue;
            return {};
        }
        if (class_decl_for_type(*source, st, scope, st.instance_registry()) != target_class) return {};
        const Scope* body = probe_class_body_scope(*target_class);
        if (!body || !target_class->bases.empty()) return {};
        // Elision removes copy/move initialization, never destruction. A
        // class-valued subobject still needs a recursive destruction proof.
        for (const auto& bucket : body->by_name) {
            for (const Declaration* member : bucket.second) {
                if (!member || !member->ast_node || member->owning_scope != body) continue;
                const Node& node = *member->ast_node;
                if ((node.kind == NodeKind::DtorDecl || node.kind == NodeKind::DtorDef)
                    && (member->is_deleted || member->access == Declaration::Access::Private
                        || member->access == Declaration::Access::Protected)) return {};
                if (member->kind != DeclKind::Variable || member->is_static_member
                    || node.children.empty()) continue;
                const Node* field_type = peel_type_alias_chain(node.children[0].get(), st,
                    body, st.instance_registry());
                field_type = ast_helpers::peel_cv(field_type);
                if (!field_type) return {};
                if (field_type->kind != NodeKind::ReferenceType
                    && field_type->kind != NodeKind::PointerType
                    && field_type->kind != NodeKind::MemberPointerType
                    && field_type->kind != NodeKind::BuiltinType) return {};
            }
        }
        const Node* construction = ast_helpers::peel_parens(args[i]);
        if (construction && construction->kind == NodeKind::CallExpr
            && construction->children.size() == 2 && construction->children[0]
            && construction->children[1]
            && class_decl_for_type(*construction->children[0], st, scope, st.instance_registry())) {
            // The argument's own construction must be usable too. The new
            // default path proves empty direct/list initialization; richer
            // constructor deduction stays deferred to the existing pipeline.
            if (!construction->children[1]->children.empty()) return {};
            bool declared_ctor = false;
            bool defaulted_ctor = false;
            std::size_t usable_default = 0;
            for (const Declaration* ctor : class_constructor_candidates(*target_class, &st)) {
                if (!ctor || ctor->is_compiler_builtin) continue;
                declared_ctor = true;
                if (param_count_min(*ctor) != 0) continue;
                if (ctor->is_template || ctor->is_deleted
                    || ctor->access == Declaration::Access::Private
                    || ctor->access == Declaration::Access::Protected) return {};
                defaulted_ctor = ctor->ast_node && ctor->ast_node->is_defaulted;
                ++usable_default;
            }
            if (declared_ctor && usable_default != 1) return {};
            if (!declared_ctor || defaulted_ctor) {
                for (const auto& bucket : body->by_name)
                    for (const Declaration* field : bucket.second) {
                        if (!field || field->kind != DeclKind::Variable || field->is_static_member
                            || !field->ast_node || field->ast_node->children.empty()) continue;
                        const Node* ft = peel_type_alias_chain(field->ast_node->children[0].get(),
                            st, body, st.instance_registry());
                        if (field->ast_node->children.size() < 3 && ft
                            && (ft->kind == NodeKind::ReferenceType
                                || (defaulted_ctor && value_category::is_cv_qualified_type(
                                    ft, KeywordId::Const, {})))) return {};
                    }
            }
        }
        // Same-type prvalues initialize the parameter directly (guaranteed
        // elision). Unknown categories cannot prove a deleted copy is needed.
        if (cat == refbind::Category::PRValue
            && class_decl_for_type(*source, st, scope, st.instance_registry()) == target_class) continue;
        if (cat != refbind::Category::LValue && cat != refbind::Category::XValue)
            return {};
        if (source->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = cat == refbind::Category::LValue
                ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
            ref->children.push_back(std::move(source));
            source = std::move(ref);
        }

        bool usable_copy = false;
        (void)probe_construct(*pt, {source.get()}, st, scope, false, false,
                              true, &usable_copy);
        if (!usable_copy) return {};
    }
    const Node* fn = d->ast_node;
    if ((fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
        || fn->children.empty() || !fn->children[0]) {
        return up;
    }
    const Node* ret = fn->children[0].get();
    if (!up.is_template) {
        if (!d->is_dependent) up.return_type = ret;
        return up;
    }
    if (!return_needs_deduction(*ret)) {
        up.return_type = ret;
        return up;
    }
    // #3037 — a non-member function template whose declared return type
    // has a placeholder (`template<class R1, class R2> auto
    // operator<=>(const D<R1>&, const D<R2>&) { return a.r <=> b.r; }`):
    // its type is deduced from the body, so a use of it — an unevaluated
    // one included — instantiates the definition ([dcl.spec.auto.general]
    // /12, [temp.inst]/8). The specialization the resolver filed for
    // exactly this key answers, once its slot is deduced; with none yet,
    // `object_call_template_winner` records the request for the resolve
    // fixpoint to file through the one request path (#1618), and the
    // next inference of the same operand finds it. The instance of a member
    // template is keyed under the class instance that declares it; one of a
    // plain class inside a class instance stays unanswered.
    const Declaration* const owner = d->owning_scope && d->owning_scope->kind == ScopeKind::Class
        ? d->owning_scope->owning_decl : nullptr;
    const bool of_instance = owner && owner->is_specialization;
    if (type_contains_auto_anchor(*ret) && d->owning_scope
        && (d->owning_scope->kind != ScopeKind::Class || of_instance
            || (owner && !scope_inside_template(owner->owning_scope)))
        && d->template_decl_node && st.instance_registry()) {
        const Declaration* inst = object_call_template_winner(
            pick, of_instance ? owner : nullptr, st, *st.instance_registry());
        const Node* ifn = inst ? inst->ast_node.get() : nullptr;
        if (ifn && (ifn->kind == NodeKind::FuncDef
                    || ifn->kind == NodeKind::FuncDecl)
            && !ifn->children.empty() && ifn->children[0]
            && !return_needs_deduction(*ifn->children[0])) {
            up.owned_return = deep_copy(*ifn->children[0]);
            up.return_type = up.owned_return.get();
        }
        return up;
    }
    if (pick.template_pack_mapping.empty() && pick.template_mapping.empty()) return up;
    SubstitutionMap types = pick.template_mapping;
    SubstitutionPackMap packs = pick.template_pack_mapping;
    std::vector<NodePtr> denoted;
    denote_arguments(types, packs, st, scope, denoted);
    // `-> decltype(f(x...))` with `X... x`
    SubstitutionPackMap with_own_packs;
    if (name_own_parameter_packs(*fn, {ret}, types, packs, with_own_packs, denoted, st)) packs = std::move(with_own_packs);
    SubstitutionResult sr = substitute(*ret, types, packs, ti);
    if (!sr.ok || !sr.tree) return up;
    if (return_needs_deduction(*sr.tree)) {
        // `-> decltype(y.base() - x.base())`: the operand over the parameters, of their substituted types.
        // A function that is only declared has no scope: its parameters are read here.
        const Scope* own = st.scope_for(fn);
        Scope declared;
        std::vector<std::unique_ptr<Declaration>> parameters;
        if (const Node* const list = own || fn->children.size() < 3 ? nullptr : fn->children[2].get();
            list && list->kind == NodeKind::ParamList) {
            declared.kind = ScopeKind::Function;
            declared.parent = d->owning_scope;
            declared.target_info = &ti;
            for (const NodePtr& p : list->children) {
                if (!p || p->kind != NodeKind::ParamDecl || p->children.size() < 2 || !p->children[1]
                    || p->children[1]->kind != NodeKind::NameRef || p->children[1]->text.empty()) continue;
                parameters.push_back(std::make_unique<Declaration>());
                Declaration& parameter = *parameters.back();
                parameter.name = p->children[1]->text;
                parameter.kind = DeclKind::Variable;
                parameter.ast_node = p.get();
                parameter.owning_scope = &declared;
                declared.by_name[parameter.name].push_back(&parameter);
            }
            own = &declared;
        }
        const Scope* const params = parameter_scope_of_atom(*ret, types, packs, st, d->owning_scope, own);
        if (params != d->owning_scope) pin_parameters(*sr.tree, *params);
        name_decltypes(sr.tree, st, params);
        if (return_needs_deduction(*sr.tree)) return up;
    }
    up.owned_return = std::move(sr.tree);
    up.return_type = up.owned_return.get();
    return up;
}
// Does only a friend declaration in a class name `d`: ordinary lookup does not find it
// ([namespace.memdef]/3), though `by_name` lists it.
bool is_only_a_friend(const Declaration& d, const target::TargetInfo& ti) {
    if (!d.declared_as_friend || !d.owning_scope) return false;
    const auto* const named = d.owning_scope->find_direct(d.name);
    return !named || std::none_of(named->begin(), named->end(), [&](const Declaration* x) {
        if (!x || x == &d || x->kind != DeclKind::Function || x->declared_as_friend
            || !function_param_lists_equal(&d, x, &ti)) return false;
        // Templates that differ in the return type are two ([temp.over.link]/6).
        const Node* const own = value_category::decl_return_slot(d);
        const Node* const other = value_category::decl_return_slot(*x);
        return !d.is_template || !x->is_template || !own || !other
            || types_equal_modulo_tparams(*own, *other, tparam_index_map(&d), tparam_index_map(x));
    });
}

}  // namespace

// A friend that no other declaration names is a candidate for the objects of its class only
// ([basic.lookup.argdep]/4).
void drop_strange_friends(CallCandidates& cc, SymbolTable& st, const Scope* scope) {
    const auto friends = std::stable_partition(cc.functions.begin(), cc.functions.end(), [&](const Declaration* d) {
        return !d || !is_only_a_friend(*d, st.target_info());
    });
    if (friends == cc.functions.end()) return;
    const AdlAssociated associated = associated_entities(cc.args_v, st, scope);
    const auto strange = std::remove_if(friends, cc.functions.end(), [&](const Declaration* d) {
        return std::none_of(associated.classes.begin(), associated.classes.end(), [&](const Declaration* cls) {
            return std::any_of(cls->hidden_friends.begin(), cls->hidden_friends.end(),
                               [&](const Declaration* f) { return f && (f == d || f->ast_node == d->ast_node); });
        });
    });
    // With no other candidate left they are judged as before: they refuse most calls themselves.
    if (strange != cc.functions.begin()) cc.functions.erase(strange, cc.functions.end());
}

}  // namespace overload_internal

// #2031 — the ONE overload resolution for a call that is never
// evaluated: the operand of `decltype` (and the trait / spec-pick folds
// that type it) is a type, so `resolve_overloads` pins its CallExpr only
// LATE — after `fold_intrinsics` and the partial-specialisation picker
// have already answered from it. The candidate set is the one
// `resolve_callee` ranks (`collect_call_candidates`: lookup at the call,
// the #1601 pin re-scope, the #682 filter, the ADL merge) and the ranker
// is its `pick_best` with a `PickProbe`; nothing is materialised (no
// registry, no diagnostics). A template winner comes back as its
// PRIMARY with `is_template` set and `return_type` only when that type
// does not depend on the deduction. A callable-object re-target, an
// ambiguous lookup or no single best → an empty pick.
// The function `callee(args)` selects, for the two questions below.
static PickResult select_unevaluated_call(SymbolTable& st, const Node& callee, Scope* scope,
                                          const Node& args, CallCandidates& cc) {
    if (callee.is_dependent || args.kind != NodeKind::ArgList) return {};
    for (const auto& c : args.children) {
        if (!c) return {};
    }
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)) {
        return {};
    }
    if (cc.went_callable_object || cc.res.is_ambiguous
        || cc.functions.empty()) {
        return {};
    }
    if (callee.kind == NodeKind::NameRef && !is_global_qualified_name(callee)) drop_strange_friends(cc, st, scope);
    // #2868 — a declaration whose written return type is the `decltype`
    // being answered right now (`auto g(int x) -> decltype(g(x))` after
    // `int g(int);`) cannot answer the call's type: it is that
    // `decltype`'s own function. Its other declarations — same scope,
    // same name, same parameter types — rank in its place.
    {
        const auto typing_itself = [](const Declaration* d) {
            const Node* fn = d ? d->ast_node.get() : nullptr;
            return fn
                && (fn->kind == NodeKind::FuncDef
                    || fn->kind == NodeKind::FuncDecl)
                && !fn->children.empty() && fn->children[0]
                && decltype_type_in_progress(*fn->children[0]);
        };
        const auto params_of = [](const Declaration* d) -> const Node* {
            const Node* fn = d ? d->ast_node.get() : nullptr;
            if (!fn || (fn->kind != NodeKind::FuncDef
                        && fn->kind != NodeKind::FuncDecl)) {
                return nullptr;
            }
            for (const auto& c : fn->children) {
                if (c && c->kind == NodeKind::ParamList) return c.get();
            }
            return nullptr;
        };
        const auto same_params = [&](const Declaration* a,
                                     const Declaration* b) {
            const Node* pa = params_of(a);
            const Node* pb = params_of(b);
            if (!pa || !pb || pa->children.size() != pb->children.size())
                return false;
            for (std::size_t i = 0; i < pa->children.size(); ++i) {
                const Node* x = pa->children[i].get();
                const Node* y = pb->children[i].get();
                if (!x || !y || x->kind != y->kind) return false;
                if (x->kind != NodeKind::ParamDecl) continue;  // `...`
                if (x->children.empty() || y->children.empty()
                    || !x->children[0] || !y->children[0]
                    || !types_equal_with_identity(*x->children[0], *y->children[0], st.target_info())) {
                    return false;
                }
            }
            return true;
        };
        std::vector<const Declaration*> kept;
        kept.reserve(cc.functions.size());
        for (const Declaration* d : cc.functions) {
            if (!typing_itself(d)) {
                kept.push_back(d);
                continue;
            }
            const auto* bucket = d->owning_scope
                ? d->owning_scope->find_direct(d->name) : nullptr;
            if (!bucket) continue;
            for (const Declaration* r : *bucket) {
                if (r && r != d && r->kind == DeclKind::Function
                    && !r->is_template && !typing_itself(r)
                    && same_params(d, r)
                    && std::find(kept.begin(), kept.end(), r) == kept.end()
                    && std::find(cc.functions.begin(), cc.functions.end(), r)
                           == cc.functions.end()) {
                    kept.push_back(r);
                }
            }
        }
        if (kept.empty()) return {};
        cc.functions = std::move(kept);
    }
    const DecltypeAnswersKept one_question;   // each function asks for the types of the same arguments
    PickProbe probe;
    ObjectArg object;
    const bool object_known = object_of_the_call(cc, scope, object, st);
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope, explicit_template_args_of(callee),
                                nullptr, &probe, object_known ? &object : nullptr);
    // `Box a(f<B>(1));` in a template where `B` depends on its parameters: each instance picks for itself.
    if (probe.viable > 1 && probe.viable_on_trust && pick.template_decl && pick.template_decl->associated_constraints()
        && request_key_is_dependent(pick.template_mapping, pick.template_pack_mapping)) return {};
    return pick;
}

UnevaluatedPick pick_unevaluated_call(SymbolTable& st,
                                      const Node& callee,
                                      Scope* scope,
                                      const Node& args, bool require_usable_parameters) {
    CallCandidates cc;
    const PickResult pick = select_unevaluated_call(st, callee, scope, args, cc);
    return unevaluated_pick_of(pick, st, scope, cc.args_v, require_usable_parameters);
}

UnevaluatedPick pick_unevaluated_operator(SymbolTable& st, std::string_view name, Scope* scope, const Node& args) {
    std::vector<const Node*> operands;
    for (const auto& c : args.children) operands.push_back(c.get());
    const std::vector<const Declaration*> functions =
        operator_non_member_candidates(st, operands, scope, name, st.instance_registry());
    if (functions.empty()) return {};
    PickProbe probe;
    return unevaluated_pick_of(pick_best(functions, operands, st, scope, nullptr, nullptr, &probe), st, scope, operands);
}

namespace overload_internal {
namespace {

// `tree`, the function `d` as substitution copied it, ready to be evaluated.
semantics::SelectedDefinition definition_of_copy(SymbolTable& st, const Declaration& d, NodePtr tree) {
    semantics::SelectedDefinition def;
    def.made_from = &d;
    // A substituted body's names are unpinned. Its parameters and variables
    // get declarations of the copy, so that an argument `n - 1` of a nested
    // call has a type and a value.
    const auto open_scope = [&](Node& n, Scope* parent, ScopeKind kind) {
        auto opened = std::make_unique<Scope>();
        opened->kind = kind;
        opened->parent = parent;
        opened->target_info = &st.target_info();
        opened->ast_node = &n;
        def.scopes.push_back(std::move(opened));
        return def.scopes.back().get();
    };
    // `typename V<char>::size_type n`: the declared type, which names no parameter of the template any more.
    const auto read_type = [&](NodePtr& type) {
        if (!type || type->kind == NodeKind::BuiltinType || tree_has_dependent_name_ref(*type)) return;
        NodePtr read = deep_copy(*type);
        const AliasReading reading = read_aliases(read, st);
        if (reading == AliasReading::Read) type = std::move(read);
        if (reading == AliasReading::Waits) note_class_request_waited_for();
    };
    std::vector<Declaration*> aliases;   // `using size = typename V<char>::size_type;` in the body
    const auto declare = [&](auto& self, Node& n, Scope* in) -> void {
        n.is_dependent = false;
        if (n.kind == NodeKind::NameRef && !n.resolved_decl)
            for (Declaration* const alias : aliases) if (alias->name == n.text) n.resolved_decl = alias;
        if (n.kind == NodeKind::UsingAliasDecl && n.children.size() == 2 && n.children[0] && n.children[1]) {
            read_type(n.children[1]);
            auto decl = std::make_unique<Declaration>();
            decl->kind = DeclKind::Type;
            decl->name = n.children[0]->text;
            decl->owning_scope = in;
            decl->ast_node = &n;
            in->by_name[decl->name].push_back(decl.get());
            aliases.push_back(decl.get());
            def.names.push_back(std::move(decl));
            return;
        }
        if (n.kind == NodeKind::Block || n.kind == NodeKind::ForStmt
            || n.kind == NodeKind::IfStmt || n.kind == NodeKind::WhileStmt) {
            Scope* own = open_scope(n, in, ScopeKind::Block);
            in->children.push_back(own);
            in = own;
        }
        if ((n.kind == NodeKind::ParamDecl || n.kind == NodeKind::VarDecl)
            && n.children.size() > 1 && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef && !n.children[1]->text.empty()) {
            auto decl = std::make_unique<Declaration>();
            decl->name = n.children[1]->text;
            decl->owning_scope = in;
            decl->ast_node = &n;
            in->by_name[decl->name].push_back(decl.get());
            def.names.push_back(std::move(decl));
        }
        for (auto& c : n.children)
            if (c) self(self, *c, in);
        if ((n.kind == NodeKind::ParamDecl || n.kind == NodeKind::VarDecl) && !n.children.empty()) read_type(n.children[0]);
    };
    declare(declare, *tree, open_scope(*tree, d.owning_scope, ScopeKind::Function));
    // `static constexpr auto test(int) -> decltype(declval<U>().size(), true)`: the value is a `bool`.
    if (NodePtr* const type = tree->children.empty() ? nullptr : &tree->children[0];
        type && *type && (*type)->kind == NodeKind::DecltypeExpr) {
        NodePtr named = infer_decltype_type(**type, st, def.scopes.front().get(), st.instance_registry());
        const Node* const plain = named
            ? peel_type_alias_chain(named.get(), st, def.scopes.front().get(), st.instance_registry()) : nullptr;
        if (plain && plain->kind == NodeKind::BuiltinType) *type = deep_copy(*plain);
    } else if (type) {
        read_type(*type);
    }
    def.tree = std::move(tree);
    return def;
}

bool declares_a_variable(const Node& n, std::string_view name) {
    return ((n.kind == NodeKind::ParamDecl || n.kind == NodeKind::VarDecl) && n.children.size() > 1 && n.children[1]
            && n.children[1]->text == name)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && declares_a_variable(*c, name); });
}

// `rank` and `twice(n)` in the body of a member of `Info<double>` are `Info<double>::rank` and `Info<double>::twice(n)`,
// where they name static members of the template and `function` has no variable of that name.
void name_class_of_members(NodePtr& n, const Scope& members, const Node& id, const Node& function) {
    if (n->kind == NodeKind::NameRef && !n->is_global_qualified) {
        const auto* const named = members.find_direct(n->text);
        if (!named || named->empty() || !std::all_of(named->begin(), named->end(), [](const Declaration* d) {
                return d && (d->kind == DeclKind::Variable || d->kind == DeclKind::Function) && d->is_static_member; })
            || declares_a_variable(function, n->text)) return;
        auto path = std::make_unique<Node>();
        path->kind = NodeKind::QualifiedName;
        path->start_loc = n->start_loc;
        path->end_loc = n->end_loc;
        path->tu_index = n->tu_index;
        path->children.push_back(deep_copy(id));
        n->resolved_decl = nullptr;
        path->children.push_back(std::move(n));
        n = std::move(path);
        return;
    }
    const Node& head = id.children[0]->kind == NodeKind::QualifiedName ? *id.children[0]->children.back() : *id.children[0];
    if (n->kind == NodeKind::QualifiedName && n->children.size() == 2 && n->children[0] && n->children[1]
        && n->children[0]->kind == NodeKind::NameRef && n->children[0]->text == head.text) {   // `Info::rank`
        n->children[0] = deep_copy(id);
        n->resolved_decl = n->children[1]->resolved_decl = nullptr;
        return;
    }
    const std::size_t end = n->kind == NodeKind::QualifiedName || n->kind == NodeKind::MemberAccess
        ? std::min<std::size_t>(1, n->children.size()) : n->children.size();   // of a path the first name is looked up here
    for (std::size_t i = 0; i < end; ++i)
        if (n->children[i]) name_class_of_members(n->children[i], members, id, function);
}

// `Id<char>::f()`, a static member function of a class template: the first pick
// of a specialisation asks before `Id<char>` is an instance.
semantics::SelectedDefinition static_member_of_template_id(SymbolTable& st, const Node& callee) {
    if (callee.kind != NodeKind::QualifiedName || callee.children.size() != 2 || !callee.children[0]
        || callee.children[0]->kind != NodeKind::TemplateId || !callee.children[1]
        || callee.children[1]->kind != NodeKind::NameRef
        || tree_has_dependent_name_ref(*callee.children[0])) return {};
    const Declaration* const primary = callee.children[0]->children.empty() || !callee.children[0]->children[0]
        ? nullptr : callee.children[0]->children[0]->resolved_decl;
    const Node* const pattern = primary && primary->kind == DeclKind::Type ? primary->template_decl_node.get() : nullptr;
    if (!pattern || !primary->ast_node || primary->ast_node->kind != NodeKind::ClassDecl
        || pattern->children.empty() || !pattern->children[0]) return {};
    const NodePtr filled = complete_defaulted_template_args(*callee.children[0], st.target_info());
    const Node& id = filled ? *filled : *callee.children[0];
    const auto& params = pattern->children[0]->children;
    if (id.children.size() < 2 || !id.children[1] || id.children[1]->children.size() != params.size()) return {};
    std::vector<const Node*> requested;
    SubstitutionMap bound;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* name = params[i] ? ast_helpers::template_param_name_node(*params[i]) : nullptr;
        requested.push_back(id.children[1]->children[i].get());
        if (!requested.back() || !params[i] || params[i]->is_pack) return {};
        if (name) bound[name->text] = requested.back();
    }
    const SpecMatch pick = select_specialization(st, *primary, requested);
    if (pick.ambiguous || pick.undecided || pick.constraint_undecided) return {};
    const Scope* members = (pick.spec ? pick.spec : primary)->introduced_scope;
    if (members && members->kind == ScopeKind::TemplateParams) {
        const auto body = std::find_if(members->children.begin(), members->children.end(),
                                       [](const Scope* c) { return c && c->kind == ScopeKind::Class; });
        members = body == members->children.end() ? nullptr : *body;
    }
    const auto* named = members && members->kind == ScopeKind::Class
        ? members->find_direct(callee.children[1]->text) : nullptr;
    const Declaration* const f = named && named->size() == 1 ? named->front() : nullptr;
    if (!f || f->kind != DeclKind::Function || !f->is_static_member || f->is_template || f->is_deleted
        || !f->member_specializations.empty()   // `template <> int Id<char>::f()`
        || (!f->is_constexpr && !f->is_consteval) || !f->ast_node || f->ast_node->kind != NodeKind::FuncDef) return {};
    SubstitutionResult copy = substitute(*f->ast_node, pick.spec ? pick.spec_mapping : bound,
                                         pick.spec_pack_mapping, st.target_info());
    if (!copy.ok || !copy.tree) return {};
    if (NodePtr* const body = copy.tree->children.empty() || !copy.tree->children.back() ? nullptr : &copy.tree->children.back()) {
        name_class_of_members(*body, *members, id, *copy.tree);
        read_constants_of_specializations(**body, st, f->owning_scope);
    }
    return definition_of_copy(st, *f, std::move(copy.tree));
}

}  // namespace
}  // namespace overload_internal

static semantics::SelectedDefinition definition_of_pick(SymbolTable& st, const PickResult& pick);

// The operator function that `x @ y` or `@x` calls, where an operand is an object of a class
// and no candidate is a member. None where another candidate, or the built-in operator with a
// conversion of the object, is not certainly worse. `built_in`: no function can be called.
static PickResult select_nonmember_operator(SymbolTable& st, const Node& e, const Scope* scope, bool& built_in) {
    const InstanceRegistry* const registry = st.instance_registry();
    std::vector<const Node*> operands;
    std::vector<const Declaration*> classes, enumerations;
    const Declaration* first = nullptr;
    std::string types;
    for (const auto& c : e.children) {
        const NodePtr type = c && !tree_has_dependent_name_ref(*c) ? infer_operand_type(*c, st, scope, registry) : nullptr;
        if (!type || tree_has_dependent_name_ref(*type)) return {};
        const Node& bare = strip_cv_ref(*type);
        if (request_class_instance(bare, st)) {
            ++g_operator_classes_waited_for;
            return {};
        }
        const Declaration* const primary =
            bare.kind == NodeKind::TemplateId ? class_template_primary(*bare.children[0]) : nullptr;
        operands.push_back(c.get());
        classes.push_back(class_instance_for_type(bare, st, scope || !primary ? scope : primary->owning_scope,
                                                  registry));
        enumerations.push_back(classes.back() ? nullptr : semantics::enumeration_type_decl_named(bare));
        if (!first) first = classes.back() ? classes.back() : enumerations.back();
        if (const Declaration* const d = classes.back() ? classes.back() : enumerations.back())
            types += std::to_string(reinterpret_cast<std::uintptr_t>(d)) + ',';
        else semantics::append_structural_key(bare, types);
    }
    if (!first || first->is_template) return {};
    const std::string name = "operator" + std::string(punct_spelling(e.punct_id));
    // `(Kind & flag) != 0` in a class template is asked in each of its instances, and each time every operator of `std`
    // was a candidate.
    const auto is_class = [](const Declaration* d) { return d && d->ast_node && d->ast_node->kind != NodeKind::EnumDecl; };
    std::string key;
    if (std::none_of(classes.begin(), classes.end(), is_class)) {
        const Scope* s = scope;
        while (s && !scope_pred::is_namespace_like(s) && s->using_directives.empty() && !s->find_direct(name)) s = s->parent;
        key = name + '@' + std::to_string(reinterpret_cast<std::uintptr_t>(s)) + ':' + types;
        if (st.built_in_operators.count(key)) {
            built_in = true;
            return {};
        }
    }
    // Asked away from the expression: what the namespace of the class sees, if that is all.
    const Scope* const from = scope ? scope : first->owning_scope;
    OperatorCandidates set = operator_candidates(st, operands, from, name, registry, &e);
    if (!set.complete || !set.members.empty()) return {};
    // One that only the place of the expression sees.
    const auto another_may_be_viable = [&] {
        for (const Declaration* d : operator_candidates(st, operands, nullptr, name, registry).non_members)
            if (std::find(set.non_members.begin(), set.non_members.end(), d) == set.non_members.end()
                && !is_only_a_friend(*d, st.target_info())   // The set has those of the operands' classes.
                && operator_candidate_may_be_viable(st, d, false, operands, from)) return true;
        return false;
    };
    if (!set.any_non_member_viable) {
        built_in = scope || !another_may_be_viable();
        // The next one may stand below a function or a using-directive that this one does not see.
        if (built_in && !key.empty() && !operator_candidates(st, operands, from, name, registry).any_non_member_viable)
            st.built_in_operators.insert(std::move(key));
        return {};
    }
    if (!overload_internal::sees_later_operators(e, scope)) {
        const Scope* const around = scope ? scope : first->introduced_scope ? first->introduced_scope : from;
        drop_declarations_after(set.non_members, overload_internal::place_that_sees_friends(e, around, set.non_members),
                                std::any_of(classes.begin(), classes.end(), is_class) ? NoneVisible::KeepAll : NoneVisible::DropLate);
    }
    if (!scope && another_may_be_viable()) return {};
    PickResult pick = pick_best(set.non_members, operands, st, from, nullptr, registry, nullptr, nullptr);
    const Declaration* const chosen = pick.template_decl ? pick.template_decl : pick.concrete;
    // What stands around the namespace of an operand may be hidden from the expression.
    if (!scope && chosen && chosen->owning_scope && chosen->owning_scope->kind != ScopeKind::Class) {
        bool associated = false;
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const Declaration* const d = classes[i] ? classes[i] : enumerations[i];
            const Scope* s = d ? d->owning_scope : nullptr;
            while (s && s->kind != ScopeKind::Namespace && s->kind != ScopeKind::Global) s = s->parent;
            associated = associated || s == chosen->owning_scope;
        }
        if (!associated) return {};
    }
    for (std::size_t i = 0; chosen && i < operands.size(); ++i) {
        if (!classes[i] && !enumerations[i]) continue;
        const Node* param = param_type_at(*chosen, static_cast<int>(i));
        if (!param) return {};
        const SubstitutionResult type = substitute(*param, pick.template_mapping, pick.template_pack_mapping,
                                                   st.target_info());
        if (!type.ok || !type.tree) return {};
        // An enumeration goes to a built-in operator as well: no other type is better than that.
        const Node& to = strip_cv_ref(*type.tree);
        if (classes[i] ? class_instance_for_type(to, st, chosen->owning_scope, registry) != classes[i]
                       : semantics::enumeration_type_decl_named(to) != enumerations[i]) return {};
    }
    return pick;
}

semantics::SelectedDefinition constexpr_definition_of_call(SymbolTable& st, const Node& call,
                                                           Scope* scope) {
    if (call.kind == NodeKind::BinaryOp || call.kind == NodeKind::UnaryOp) {
        bool built_in = false;
        semantics::SelectedDefinition def = definition_of_pick(st, select_nonmember_operator(st, call, scope, built_in));
        def.built_in = built_in;
        return def;
    }
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2 || !call.children[0]
        || !call.children[1])
        return {};
    if (semantics::SelectedDefinition member = static_member_of_template_id(st, *call.children[0]);
        member.tree) return member;
    if (call.children[0]->kind == NodeKind::MemberAccess) {   // `x.f(1)`
        PickResult pick;
        (void)pick_unevaluated_callee(st, call, scope, nullptr, &pick);
        return definition_of_pick(st, pick);
    }
    if (!scope) {
        // Asked away from the call: from where its pinned name is declared.
        // A qualified name is looked up from its first component.
        const Node* name = call.children[0].get();
        // (`Plain::has<int>` is an id whose name is qualified.)
        while (name && (name->kind == NodeKind::QualifiedName || name->kind == NodeKind::TemplateId) && !name->resolved_decl
               && !name->children.empty())
            name = name->children.front().get();
        const Declaration* pinned = name ? name->resolved_decl : nullptr;
        if (pinned) scope = pinned->owning_scope;
        else if (!name || !name->ordinary_lookup_scope) {
            // `lim()` in the declaration that is judged: a member of the class it is in.
            scope = const_cast<Scope*>(current_substitution_scope());
            if (!scope) return {};
        }
    }
    // An argument may be a call that nothing has resolved: `A::limit(two(4))` in a requires-clause.
    UnevaluatedOperandScope unevaluated(scope);
    CallCandidates cc;
    const PickResult pick = select_unevaluated_call(st, *call.children[0], scope, *call.children[1], cc);
    if (cc.functions.empty()) {
        // `Box<int>::fits<T>()` in the declaration of `n::f`, asked in `main`: the template `Box` is a name in `n`.
        const Node* const path = call.children[0]->kind == NodeKind::TemplateId && !call.children[0]->children.empty()
            ? call.children[0]->children[0].get() : call.children[0].get();
        const Node* const head = path && path->kind == NodeKind::QualifiedName && !path->is_global_qualified
            && !path->children.empty() ? path->children[0].get() : nullptr;
        const Declaration* const box = head && head->kind == NodeKind::TemplateId && !head->children.empty() && head->children[0]
            ? head->children[0]->resolved_decl : nullptr;
        if (box && box->kind == DeclKind::Type && box->owning_scope && box->owning_scope != scope
            && box->owning_scope->kind == ScopeKind::Namespace) {
            CallCandidates there;
            return definition_of_pick(st, select_unevaluated_call(st, *call.children[0], box->owning_scope,
                                                                  *call.children[1], there));
        }
    }
    // `sz(T{})` over `inline constexpr Sz sz;`: the call operator of the object.
    if (cc.went_callable_object && !cc.res.is_ambiguous && !cc.functions.empty()) {
        PickProbe probe;
        ObjectArg object;
        const bool object_known = object_of_the_call(cc, scope, object, st);
        return definition_of_pick(st, pick_best(cc.functions, cc.args_v, st, scope, nullptr, nullptr, &probe,
                                                object_known ? &object : nullptr));
    }
    return definition_of_pick(st, pick);
}

semantics::SelectedDefinition constexpr_constructor(SymbolTable& st, const Declaration& cls, const std::vector<const Node*>& args,
                                                    Scope* scope) {
    if (cls.is_template || std::any_of(args.begin(), args.end(), [](const Node* a) { return !a || tree_has_dependent_name_ref(*a); })) return {};
    UnevaluatedOperandScope unevaluated(scope);
    return definition_of_pick(st, best_constructor(cls, args, st, scope, st.instance_registry(), /*allow_explicit=*/true));
}

static semantics::SelectedDefinition definition_of_pick(SymbolTable& st, const PickResult& pick) {
    semantics::SelectedDefinition def;
    if (pick.concrete && !pick.template_decl) {
        if (!pick.concrete->is_deleted) def.function = pick.concrete;
        return def;
    }
    const Declaration* d = pick.template_decl;
    if (!d || d->kind != DeclKind::Function || d->is_deleted
        || (!d->is_constexpr && !d->is_consteval && !semantics::is_call_operator_of_a_stateless_closure(*d)) || !d->ast_node
        || (d->ast_node->kind != NodeKind::FuncDef && d->ast_node->kind != NodeKind::CtorDef))
        return {};
    for (const auto& [name, bound] : pick.template_mapping)
        if (!bound || tree_has_dependent_name_ref(*bound)) return {};
    for (const auto& [name, pack] : pick.template_pack_mapping)
        for (const Node* bound : pack)
            if (!bound || tree_has_dependent_name_ref(*bound)) return {};
    // `template <> int f<int>(int)` before the definition of `f` is filed under the declaration above it.
    const Declaration* const earlier = st.specializations_of(d).empty() ? instantiate_internal::specialized_declaration_of(st, *d) : nullptr;
    if (earlier || !st.specializations_of(d).empty()) {
        const Node* params = d->template_decl_node && !d->template_decl_node->children.empty()
            ? d->template_decl_node->children[0].get() : nullptr;
        if (!params || !pick.template_pack_mapping.empty()) return {};
        std::vector<const Node*> requested;
        for (const auto& p : params->children) {
            const Node* name = p && !p->children.empty() ? p->children.back().get() : nullptr;
            for (const auto& c : p->children)
                if (c && c->kind == NodeKind::NameRef && pick.template_mapping.count(c->text))
                    name = c.get();
            const auto it = name ? pick.template_mapping.find(name->text)
                                 : pick.template_mapping.end();
            if (it == pick.template_mapping.end()) return {};
            requested.push_back(it->second);
        }
        const SpecMatch match = select_specialization(st, earlier ? *earlier : *d, requested);
        if (match.ambiguous || match.undecided || match.constraint_undecided) return {};
        if (match.spec) {
            def.function = match.spec;
            return def;
        }
    }
    // For `A... a` the copy has a parameter for each element, as an instance has, and the body names those.
    NodePtr copy;
    std::size_t list = 0;   // the place of the parameter list
    SubstitutionPackMap packs = pick.template_pack_mapping;
    std::vector<NodePtr> expanded;
    for (std::size_t i = 0; i < d->ast_node->children.size() && !copy; ++i) {
        const Node* const c = d->ast_node->children[i].get();
        if (!c || c->kind != NodeKind::ParamList || c->children.empty() || !c->children.back() || !c->children.back()->is_pack) continue;
        copy = deep_copy(*d->ast_node);
        list = i;
    }
    if (copy) {
        const NodePtr pack = std::move(copy->children[list]->children.back());
        copy->children[list]->children.pop_back();
        std::vector<NodePtr> types;
        if (pack->kind != NodeKind::ParamDecl || pack->children.empty() || !pack->children[0]
            || !element_types_of_pack(*pack, pick.template_mapping, pick.template_pack_mapping, types, st)) return {};
        const Node* const name = pack->children.size() > 1 && pack->children[1] && pack->children[1]->kind == NodeKind::NameRef
            && !pack->children[1]->text.empty() ? pack->children[1].get() : nullptr;
        if (name) packs[name->text].clear();
        for (NodePtr& type : types) {
            auto param = std::make_unique<Node>();
            param->kind = NodeKind::ParamDecl;
            param->start_loc = pack->start_loc;
            param->end_loc = pack->end_loc;
            param->children.push_back(std::move(type));
            if (name) {
                auto own = std::make_unique<Node>();
                own->kind = NodeKind::NameRef;
                own->text = st.intern(std::string(name->text) + '_' + std::to_string(expanded.size()));
                own->start_loc = pack->start_loc;
                own->end_loc = pack->end_loc;
                packs[name->text].push_back(own.get());
                param->children.push_back(std::move(own));
            }
            expanded.push_back(std::move(param));
        }
    }
    SubstitutionResult sr = substitute(copy ? *copy : *d->ast_node, pick.template_mapping, packs, st.target_info());
    if (!sr.ok || !sr.tree) return {};
    if (copy) {
        Node& params = *sr.tree->children[list];
        for (NodePtr& param : expanded) params.children.push_back(std::move(param));
    }
    if (Node* const body = sr.tree->children.empty() ? nullptr : sr.tree->children.back().get())
        read_constants_of_specializations(*body, st, d->owning_scope);
    def = definition_of_copy(st, *d, std::move(sr.tree));
    if (def.tree && semantics::asks_the_backend() && st.instance_registry()) {
        auto own = std::make_shared<PickResult>();
        own->template_decl = d;
        const auto keep = [&](const Node* bound) {
            own->mapping_storage.push_back(deep_copy(*bound));
            return own->mapping_storage.back().get();
        };
        for (const auto& [name, bound] : pick.template_mapping) own->template_mapping[name] = keep(bound);
        for (const auto& [name, pack] : pick.template_pack_mapping) {
            auto& elements = own->template_pack_mapping[name];
            for (const Node* bound : pack) elements.push_back(keep(bound));
        }
        def.instance = [own, &st] { return object_call_template_winner(*own, nullptr, st, *st.instance_registry()); };
    }
    return def;
}

bool member_object_is_const(const Node& member_access, const Scope* scope, SymbolTable& st) {
    ObjectArg object;
    return member_object_arg(member_access, scope, object, &st) && object.is_const;
}

bool request_parameter_class(const Node& t, const Scope* scope, SymbolTable& st) {
    const Node* const written = peel_type_alias_chain(&strip_cv_ref(t), st, scope, st.instance_registry());
    const Node* const cls = written ? &strip_cv_ref(*written) : nullptr;
    if (!cls || cls->kind != NodeKind::TemplateId) return false;
    // While the `E<int>` of a namespace is not made, the lookup finds one of a namespace around it.
    const auto in_namespace = [](const Declaration* d) {
        const Scope* const s = d ? d->owning_scope : nullptr;
        return s && (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) ? s : nullptr;
    };
    const Declaration* const made = class_instance_for_type(*cls, st, scope, st.instance_registry());
    const Scope* const at = in_namespace(made);
    const Scope* const of = at && !made->is_specialization ? in_namespace(class_template_primary(*cls->children[0])) : nullptr;
    return (!made || (of && of != at)) && request_class_instance(*cls, st);
}

// #2031 — the member-call half, over the SAME set `resolve_member_call`
// ranks (`member_call_candidates`: concrete methods AND member
// templates) ranked as it ranks: #2043 — the receiver is the implicit
// object argument (`ObjectArg`, `object_param_rank` inside `pick_best`)
// when its cv is known — here also when the caller read a const
// receiver TYPE (`recv_is_const`) — else the pre-#2043 ref-qualifier
// narrowing with no object ICS. Fewer than two candidates → an empty pick (the caller's
// single-candidate path answers).
UnevaluatedPick pick_unevaluated_among(
        const std::vector<Declaration*>& hit, const Node& member_access,
        bool recv_is_const, const Node& args, SymbolTable& st,
        const Scope* scope, std::size_t min_candidates,
        std::optional<bool>* nothrow, PickResult* picked) {
    if (args.kind != NodeKind::ArgList) return {};
    std::vector<const Node*> args_v;
    args_v.reserve(args.children.size());
    for (const auto& c : args.children) {
        if (!c) return {};
        args_v.push_back(c.get());
    }
    std::vector<const Declaration*> all =
        member_call_candidates(hit, /*is_dtor_call=*/false);
    if (all.empty() || all.size() < min_candidates) return {};
    // #2043 — the receiver is the implicit object argument, ranked by
    // `pick_best` exactly as `resolve_member_call` ranks it (the
    // "same constness first" stand-in is retired): a non-const member
    // is not viable on a const receiver, a static one always is.
    ObjectArg object;
    bool object_known = member_object_arg(member_access, scope, object, &st);
    if (!object_known && recv_is_const) {
        // The caller read a const-qualified receiver TYPE.
        object.is_const = true;
        object.is_rvalue = member_access.punct_id != PunctuatorId::Arrow
            && member_access.children[0]
            && member_receiver_is_rvalue(*member_access.children[0], &st, scope);
        object_known = true;
    }
    if (!object_known) narrow_ref_qualified_members(all, member_access, &st, scope);
    PickProbe probe;
    const Node* const written = member_access.children.size() == 2 && member_access.children[1]
        ? explicit_template_args_of(*member_access.children[1]) : nullptr;
    PickResult pick = pick_best(all, args_v, st, scope, written, st.instance_registry(),
                                &probe, object_known ? &object : nullptr);
    if (pick.template_decl || pick.concrete) {
        if (nothrow) *nothrow = declared_nothrow(pick.template_decl ? *pick.template_decl : *pick.concrete, st, &pick,
                                                 args_v.size());
        UnevaluatedPick out = unevaluated_pick_of(pick, st, scope, args_v);
        if (picked) *picked = std::move(pick);
        return out;
    }
    // No candidate is viable while the class of a parameter has no instance: a later pass selects one.
    if (nothrow && !semantics::in_final_fold()) {
        for (const Declaration* d : all)
            for (int i = 0; i < param_count(*d) && !d->is_template; ++i)
                if (const Node* const p = param_type_at(*d, i)) (void)request_parameter_class(*p, d->owning_scope, st);
    }
    return {};
}

UnevaluatedPick pick_unevaluated_callee(SymbolTable& st, const Node& call, Scope* scope,
                                        std::optional<bool>* nothrow, PickResult* picked) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2 || !call.children[0]
        || !call.children[1] || call.children[1]->kind != NodeKind::ArgList) return {};
    // An argument `f<P>()` has the type of the specialization, defaulted template arguments included.
    UnevaluatedOperandScope unevaluated(scope);
    const Node* callee = call.children[0].get();
    while (callee->kind == NodeKind::ParenExpr && callee->children.size() == 1
           && callee->children[0]) callee = callee->children[0].get();
    if (callee->kind != NodeKind::MemberAccess) {
        CallCandidates cc;
        const PickResult pick = select_unevaluated_call(st, *callee, scope, *call.children[1], cc);
        if (nothrow && (pick.template_decl || pick.concrete))
            *nothrow = declared_nothrow(pick.template_decl ? *pick.template_decl : *pick.concrete, st, &pick, cc.args_v.size());
        return unevaluated_pick_of(pick, st, scope, cc.args_v);
    }
    if (callee->children.size() != 2 || !callee->children[0] || !callee->children[1]) return {};
    // `x.B::m(1)` calls the `m` of `B`.
    const Node* member = callee->children[1].get();
    NodePtr qualifier;
    if (member->kind == NodeKind::QualifiedName && member->children.size() >= 2 && member->children[0]) {
        qualifier = deep_copy(member->children.size() == 2 ? *member->children[0] : *member);
        if (member->children.size() > 2) {
            qualifier->children.pop_back();
            qualifier->resolved_decl = nullptr;
        }
        member = member->children.back().get();
    }
    if (member && member->kind == NodeKind::TemplateId && !member->children.empty()) member = member->children[0].get();
    if (!member || member->kind != NodeKind::NameRef) return {};
    const NodePtr type = infer_unevaluated_type(*callee->children[0], st, scope);
    const Node* t = type.get();
    const auto peel_cv_ref = [&] {
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) t = t->children.back().get();
    };
    peel_cv_ref();
    if (callee->punct_id == PunctuatorId::Arrow) {
        // A class's own `->` is not followed.
        if (!t || t->kind != NodeKind::PointerType || t->children.empty()) return {};
        t = t->children[0].get();
        peel_cv_ref();
    }
    if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
               && t->kind != NodeKind::TemplateId)) return {};
    const Declaration* cls = probe_resolve_class_decl(*t, st, scope);
    if (qualifier && cls && !cls->is_template) {
        const Declaration* const object = cls;
        cls = class_decl_for_type(*qualifier, st, scope, st.instance_registry());
        if (!cls) cls = class_decl_for_type(*qualifier, st, class_scope_of(*object), st.instance_registry());
        if (cls != object && !(cls && concrete_base_relation(object, cls, st) != BaseRelation::None)) return {};
    }
    const Scope* members = cls && !cls->is_template ? class_scope_of(*cls) : nullptr;
    if (!members) return {};
    std::vector<Declaration*> hit;
    const std::string_view name = member->text;
    class_own_member_set(members, name, hit);
    if (hit.empty()) {
        bool ambiguous = false, undecided = false;
        collect_class_base_members(cls, name, hit, ambiguous, &undecided);
        if (ambiguous || undecided) return {};
    }
    return pick_unevaluated_among(hit, *callee, member_object_is_const(*callee, scope, st),
                                  *call.children[1], st, scope, 1, nothrow, picked);
}

// overload.h
bool callee_is_object(SymbolTable& st, const Node& name, const Scope* scope, const Declaration** named) {
    const Node* const callee = &name;
    switch (callee->kind) {
    case NodeKind::NameRef:
    case NodeKind::QualifiedName: {
        const Declaration* d = callee->resolved_decl;
        if (!d && callee->kind == NodeKind::QualifiedName
            && !callee->children.empty() && callee->children.back()) {
            d = callee->children.back()->resolved_decl;
        }
        // `X<A>::f` of an instance: a static data member.
        const Declaration* const cls = !d && callee->kind == NodeKind::QualifiedName && callee->children.size() == 2
                && callee->children[0] && callee->children[1] && callee->children[1]->kind == NodeKind::NameRef
            ? class_instance_for_type(*callee->children[0], st, scope, st.instance_registry()) : nullptr;
        if (cls) {
            const ClassMembers members = class_member_lookup(*cls, *callee->children[1], st);
            if (members.found && !members.unknown && members.found->size() == 1) d = members.found->front();
        }
        if (!d && callee->kind == NodeKind::NameRef && scope) {
            LookupRequest req;
            req.path = {callee->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            const LookupResult res = lookup(st, req);
            if (!res.is_ambiguous && res.candidates.size() == 1) {
                d = res.candidates.front();
            }
        }
        if (!d || d->kind != DeclKind::Variable) return false;
        if (named) *named = d;
        break;
    }
    case NodeKind::MemberAccess: {
        // `s.f(1)` with a data member `f` is a call through the object `s.f`.
        const Declaration* const field = member_access_field_decl(*callee, st, scope, st.instance_registry());
        if (named) *named = field;
        return field != nullptr;
    }
    case NodeKind::TemplateId:   // `mk<int>(1)` with `template <class T> constexpr Make<T> mk;`
        return value_category::names_variable_template(*callee);
    default:
        break;
    }
    return true;
}

namespace overload_internal {
namespace {

// The operator expression `a @ b`, `@a` or `a, b`.
struct OperatorUse {
    std::string name;
    std::vector<const Node*> operands;
    std::vector<std::string> rewritten;   // the other names a comparison looks up
    bool comparison = false;
    bool builtin_fallback = false;   // [over.match.oper]/9: `,` and unary `&`
    Node zero;                       // the operand `x++` passes, [over.inc]/1
};
// False where `e` is none, or an assignment.
bool read_operator_use(const Node& e, SymbolTable& st, const Scope* scope, OperatorUse& use) {
    use.zero.kind = NodeKind::IntegerLit;
    use.zero.start_loc = e.start_loc;
    use.zero.end_loc = e.end_loc;
    if (e.kind == NodeKind::BinaryOp && e.children.size() == 2
        && e.children[0] && e.children[1]) {
        switch (e.punct_id) {
        case PunctuatorId::Plus: case PunctuatorId::Minus:
        case PunctuatorId::Star: case PunctuatorId::Slash:
        case PunctuatorId::Percent: case PunctuatorId::Amp:
        case PunctuatorId::Pipe: case PunctuatorId::Caret:
        case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
        case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr:
        case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign:
        case PunctuatorId::ArrowStar:
            break;
        // The candidates of both operand orders and of the rewritten names
        // ([over.match.oper]/3.4), each to be refused.
        case PunctuatorId::NotEqual:
            use.rewritten.push_back("operator==");
            use.comparison = true;
            break;
        case PunctuatorId::Less: case PunctuatorId::Greater:
        case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
            use.rewritten.push_back("operator<=>");
            use.comparison = true;
            break;
        case PunctuatorId::Equal: case PunctuatorId::Spaceship:
            use.comparison = true;
            break;
        default:
            return false;
        }
        use.name = "operator" + std::string(punct_spelling(e.punct_id));
        use.operands = {e.children[0].get(), e.children[1].get()};
    } else if (e.kind == NodeKind::UnaryOp && e.children.size() == 1
               && e.children[0]) {
        switch (e.punct_id) {
        case PunctuatorId::Plus: case PunctuatorId::Minus:
        case PunctuatorId::Tilde: case PunctuatorId::LogicalNot:
        case PunctuatorId::Star:
        case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
            break;
        case PunctuatorId::Amp:
            use.builtin_fallback = true;
            break;
        default:
            return false;
        }
        use.name = "operator" + std::string(punct_spelling(e.punct_id));
        use.operands = {e.children[0].get()};
    } else if (e.kind == NodeKind::PostfixUnaryOp && e.children.size() == 1 && e.children[0]
               && (e.punct_id == PunctuatorId::PlusPlus
                   || e.punct_id == PunctuatorId::MinusMinus)) {
        use.name = "operator" + std::string(punct_spelling(e.punct_id));
        use.operands = {e.children[0].get(), &use.zero};
    } else if (e.kind == NodeKind::SubscriptExpr && e.children.size() == 2
               && e.children[0] && e.children[1]) {
        use.name = "operator[]";
        use.operands = {e.children[0].get(), e.children[1].get()};
    } else if (e.kind == NodeKind::CallExpr && e.children.size() == 2 && e.children[0]
               && e.children[1] && e.children[1]->kind == NodeKind::ArgList
               && callee_is_object(st, *ast_helpers::peel_parens(e.children[0].get()), scope)) {
        // A call through an object, `dv<T&>()(1)`.
        use.name = "operator()";
        use.operands = {e.children[0].get()};
        for (const auto& a : e.children[1]->children) {
            if (!a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList)
                return false;
            use.operands.push_back(a.get());
        }
    } else if (e.kind == NodeKind::CommaExpr && e.children.size() >= 2
               && e.children[0] && e.children[1]) {
        // The FIRST comma only: `a, b, c` is `(a, b), c`, and the left
        // operand of the second one is the first one's result.
        use.name = "operator,";
        use.operands = {e.children[0].get(), e.children[1].get()};
        use.builtin_fallback = true;
    } else {
        return false;
    }
    return !tree_has_dependent_name_ref(e);
}

}  // namespace
}  // namespace overload_internal

// #2786 — see overload.h.
bool expression_provably_selects_deleted(const Node& e, SymbolTable& st, const Scope* scope,
                                         const Scope* access_from, bool throwing) {
    const InstanceRegistry* registry = st.instance_registry();
    auto typed = [&](const std::vector<const Node*>& args,
                     std::vector<NodePtr>& out) {
        for (const Node* a : args) {
            if (!a) return false;
            NodePtr t = infer_operand_type(*a, st, scope, registry);
            if (!t || tree_has_dependent_name_ref(*t)) return false;
            out.push_back(std::move(t));
        }
        return true;
    };
    // ── member call `recv.m(args)` / `p->m(args)` ───────────────────
    // When every NON-deleted candidate is provably not viable and the
    // set holds a deleted one, the best viable function is either that
    // deleted one or none — ill-formed either way.
    if (e.kind == NodeKind::CallExpr && e.children.size() == 2
        && e.children[0] && e.children[1]
        && e.children[0]->kind == NodeKind::MemberAccess
        && e.children[1]->kind == NodeKind::ArgList
        && !callee_is_object(st, *e.children[0], scope)) {
        UnevaluatedOperandScope unevaluated(scope);
        MemberCallSet m;
        bool any_deleted = false;
        if (!read_member_call_set(e, st, scope, m)) return false;
        if (member_call_candidates_refused(m, st, scope, any_deleted,
                                           /*ranker_proof=*/true, access_from, throwing)) return any_deleted;
        if (m.written) return false;
        // Or every function that may take the arguments makes a parameter it may not.
        bool any = false;
        for (const Declaration* d : m.raw) {
            if (throwing || !d || d->kind != DeclKind::Function) return false;
            if (instance_beside_its_template(d, m.raw)
                || (m.raw.size() > 1
                    && candidate_refused_by_proof(st, d, m.args, m.arg_types, m.raw, scope))) continue;
            if (!takes_a_deleted_copy(*d, m.args, m.arg_types, st, scope)
                && !uses_a_barred_conversion(*d, m.args, st, scope)) return false;
            any = true;
        }
        return any;
    }
    // ── operator expression `a @ b` / `@a` / `a, b` ─────────────────
    OperatorUse use;
    if (!read_operator_use(e, st, scope, use)) return false;
    const std::string& name = use.name;
    const std::vector<const Node*>& operands = use.operands;
    std::vector<std::string>& rewritten = use.rewritten;
    const bool comparison = use.comparison, builtin_fallback = use.builtin_fallback;
    std::vector<NodePtr> types;
    if (!typed(operands, types)) return false;
    if (throwing) {
        const OperatorChoice choice = choose_operator(e, st, scope, &e);
        if (choice.function && declared_throwing(*choice.function, st, nullptr)) return true;
        if (choice.function && choice.function->is_template) {
            // `noexcept(sizeof(T) > 4)` is asked with the arguments that are deduced.
            std::vector<const Node*> given = operands;
            if (choice.reversed) std::reverse(given.begin(), given.end());
            if (choice.member) given.erase(given.begin());
            UnevaluatedOperandScope unevaluated(scope);
            const PickResult pick = pick_best({choice.function}, given, st, scope, nullptr, registry);
            if (pick.template_decl && declared_nothrow(*pick.template_decl, st, &pick, given.size()) == false) return true;
        }
    }
    const auto barred = [&](const Declaration* d, bool member, const Declaration* object_class = nullptr) {
        return (member ? deleted_or_inaccessible(d, access_from, object_class, st) : decl_is_deleted(d))
            || (comparison && d && defaulted_comparison_is_deleted(*d, st))
            || (throwing && d && declared_throwing(*d, st, nullptr));
    };
    const auto names_its_parameter = [](const Declaration& d, const Node& type) {
        std::vector<const Node*> todo{&type};
        while (!todo.empty()) {
            const Node* const n = todo.back();
            todo.pop_back();
            if (n->kind == NodeKind::NameRef && is_template_parameter_of(d, n->text)) return true;
            for (const auto& c : n->children) if (c) todo.push_back(c.get());
        }
        return false;
    };
    // Is `d` viable by standard conversions, and does it take an operand of a class or an enumeration
    // as what it is? A built-in candidate has to convert that operand, so it is not the better one.
    const auto beats_built_in = [&](const Declaration* d, bool member, const std::vector<const Node*>& args,
                                    const std::vector<NodePtr>& at) {
        if (!d || !d->ast_node || (!d->is_template && d->associated_constraints()) || decl_has_c_ellipsis(*d)
            || ast_helpers::has_explicit_object_parameter(*d->ast_node)
            || param_count(*d) + (member ? 1 : 0) != static_cast<int>(args.size())) return false;
        ObjectArg object;
        if (member && (!expression_object_arg(*args[0], scope, object, &st)
                       || object_param_rank(*d, object) == kRankIncompat)) return false;
        bool as_it_is = member;
        if (d->is_template) {
            UnevaluatedOperandScope unevaluated(scope);
            PickProbe probe;
            const std::vector<const Node*> given(args.begin() + (member ? 1 : 0), args.end());
            if (!pick_best({d}, given, st, scope, nullptr, nullptr, &probe).template_decl || probe.ambiguous
                || probe.undecided) return false;
        }
        for (std::size_t i = member ? 1 : 0; i < args.size(); ++i) {
            const Node* const p = param_type_at(*d, static_cast<int>(i) - (member ? 1 : 0));
            if (p && d->is_template && (tree_has_dependent_name_ref(*p) || names_its_parameter(*d, *p))) {
                as_it_is |= class_instance_for_type(*at[i], st, scope, registry) != nullptr;   // deduced from it
                continue;
            }
            if (!p || tree_has_dependent_name_ref(*p)) return false;
            const StandardSequence s = standard_sequence(*args[i], *at[i], arg_category(*args[i], at[i].get(), st, scope),
                                                         *p, st, scope, d->owning_scope);
            if (s.state != StandardSequence::State::Viable) return false;
            as_it_is |= s.yields.named && s.yields.levels.size() == 1 && (s.yields.is_class || s.identity);
        }
        return as_it_is;
    };
    const auto barred_one_beats_built_in = [&](const std::string& op, const std::vector<const Node*>& args,
                                               const std::vector<NodePtr>& at) {
        const OperatorCandidates cands = operator_candidates(st, args, scope, op, registry, &e);
        const Declaration* const object_class = class_instance_for_type(*at[0], st, scope, registry);
        return cands.complete
            && (std::any_of(cands.members.begin(), cands.members.end(), [&](const Declaration* d) {
                    return barred(d, true, object_class) && beats_built_in(d, true, args, at); })
                || std::any_of(cands.non_members.begin(), cands.non_members.end(), [&](const Declaration* d) {
                    return barred(d, false) && beats_built_in(d, false, args, at); }));
    };
    const std::vector<const Node*> reversed{operands.back(), operands.front()};
    std::vector<NodePtr> reversed_types;
    if (comparison && !typed(reversed, reversed_types)) return false;
    // No built-in candidate can be viable: one operand is a class that
    // converts to nothing. (`,` and unary `&` have no built-in candidates
    // at all, [over.match.oper]/3.3, but fall back to the built-in
    // meaning when no function is viable — handled below.)
    bool any_deleted = false;
    if (!builtin_fallback) {
        const bool takes_null = name == "operator==" || name == "operator!=" || name == "operator!"
            || name == "operator&&" || name == "operator||" || name == "operator=" || name == "operator()";
        bool blocked = false;
        for (const NodePtr& t : types) {
            // One that calls a deleted or inaccessible conversion function is no better than none.
            any_deleted = !throwing && name != "operator=" && name != "operator()"
                && converts_by_barred_functions_alone(*t, st, scope, access_from);
            if (any_deleted || type_reaches_no_builtin_operator(st, *t, scope, takes_null)) { blocked = true; break; }
        }
        const auto user_type = [&](const NodePtr& t) {
            return !names_scalar_type(&strip_cv_ref(*t), st, scope, /*enums=*/false); };
        if (!blocked && std::any_of(types.begin(), types.end(), user_type)) {
            blocked = barred_one_beats_built_in(name, operands, types)
                || ((name == "operator==" || name == "operator<=>")
                    && barred_one_beats_built_in(name, reversed, reversed_types));
            for (const std::string& op : rewritten)
                blocked = blocked || barred_one_beats_built_in(op, operands, types)
                    || barred_one_beats_built_in(op, reversed, reversed_types);
        }
        if (!blocked) return false;
    }
    std::vector<const Declaration*> deleted_non_members;
    // True when every candidate that is neither deleted nor inaccessible is refused.
    const auto refused = [&](const std::string& op, const std::vector<const Node*>& operands,
                             const std::vector<NodePtr>& types, bool rewritten_one = false) {
        OperatorCandidates cands = operator_candidates(st, operands, scope, op, registry, &e);
        if (!cands.complete) return false;
        if (rewritten_one && op == "operator==") keep_rewrite_targets(cands, *operands[0], st, scope, registry);
        std::vector<const Node*> explicit_args(operands.begin() + 1, operands.end());
        std::vector<NodePtr> explicit_types;
        if (!typed(explicit_args, explicit_types)) return false;
        const bool args_read = operator_args_fully_read(st, operands, scope);
        const Declaration* const object_class = class_instance_for_type(*types[0], st, scope, registry);
        // One that converts an operand by such a function is as good as deleted.
        const auto converts_by_barred = [&](const Declaration* d, const std::vector<const Node*>& args) {
            const bool found = !throwing && d && !d->is_template && d->ast_node
                && !ast_helpers::has_explicit_object_parameter(*d->ast_node) && uses_a_barred_conversion(*d, args, st, scope);
            any_deleted |= found;
            return found;
        };
        for (const Declaration* d : cands.members) {
            if (barred(d, true, object_class)) { any_deleted = true; continue; }
            if (!candidate_provably_not_viable(st, d, explicit_args, explicit_types,
                                               cands.members, scope)
                && operator_candidate_may_be_viable(st, d, true, operands, args_read,
                                                    scope)
                && !converts_by_barred(d, explicit_args))
                return false;
        }
        for (const Declaration* d : cands.non_members) {
            if (barred(d, false)) {
                any_deleted = true;
                deleted_non_members.push_back(d);
                continue;
            }
            if (!candidate_provably_not_viable(st, d, operands, types,
                                               cands.non_members, scope)
                && operator_candidate_may_be_viable(st, d, false, operands, args_read,
                                                    scope)
                && !operator_template_refuses(st, *d, false, operands, scope)
                && !converts_by_barred(d, operands))
                return false;
        }
        return true;
    };
    if (!refused(name, operands, types)) return false;
    if (comparison) {
        if (name == "operator==" || name == "operator<=>") rewritten.push_back(name);
        for (const std::string& op : rewritten)
            if ((op != name && !refused(op, operands, types, true))
                || !refused(op, reversed, reversed_types, true)) return false;
    }
    if (!any_deleted) return false;
    if (!builtin_fallback) return true;
    // `,` / unary `&`: only a deleted candidate that IS viable makes the
    // expression ill-formed; with none viable the built-in operator
    // applies: one that takes the operands by standard conversions, or
    // a unique, decided winner among the deleted non-members.
    if (barred_one_beats_built_in(name, operands, types)) return true;
    if (deleted_non_members.empty()) return false;
    UnevaluatedOperandScope unevaluated(scope);
    PickProbe probe;
    const PickResult pick = pick_best(deleted_non_members, operands, st, scope,
                                      nullptr, nullptr, &probe);
    const Declaration* winner = pick.template_decl ? pick.template_decl : pick.concrete;
    return winner && !probe.ambiguous && !probe.undecided;
}

// c1_d — a call through a CLOSURE object whose every `operator()` is a
// non-template the arguments provably cannot call: `lam(L{})` for
// `[](int x) { … }`. [over.call.object]/1-2: the candidates are the
// closure's function call operators and, for a captureless lambda, the
// surrogate of its conversion to a pointer to function — which has the
// SAME parameter types ([expr.prim.lambda.closure]/8), so the same
// per-candidate proof (`candidate_refused_by_proof`, the one used for a
// call by name) refuses both. A generic lambda (an `operator()`
// template), an untyped argument or a pack argument → no proof.
static bool closure_call_provably_not_viable(SymbolTable& st,
                                             const Declaration* cls,
                                             const Node& call,
                                             const Scope* scope) {
    if (!cls || !verdict_is_closure_class(cls) || call.children.size() != 2
        || !call.children[1] || call.children[1]->kind != NodeKind::ArgList) {
        return false;
    }
    const Scope* cs = class_scope_of(*cls);
    const std::vector<Declaration*>* ops = cs ? cs->find_direct("operator()")
                                              : nullptr;
    if (!ops || ops->empty()) return false;
    std::vector<const Node*> args;
    std::vector<NodePtr> types;
    const InstanceRegistry* registry = st.instance_registry();
    for (const NodePtr& a : call.children[1]->children) {
        if (!a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList) return false;
        NodePtr t = infer_operand_type(*a, st, scope, registry);
        if (!t || tree_has_dependent_name_ref(*t)) return false;
        args.push_back(a.get());
        types.push_back(std::move(t));
    }
    const std::vector<const Declaration*> raw(ops->begin(), ops->end());
    for (const Declaration* d : raw) {
        if (!d || d->kind != DeclKind::Function || decl_is_deleted(d)) return false;
        if (instance_beside_its_template(d, raw)) continue;
        if (candidate_substitution_fails(st, d, args, scope)) continue;
        if (d->is_template || d->template_decl_node
            || !candidate_refused_by_proof(st, d, args, types, raw, scope)) return false;
    }
    return true;
}

// See overload.h.
bool member_refuses_object(const Declaration& d, bool is_const, bool is_volatile, bool is_rvalue) {
    return object_param_rank(d, {is_const, is_volatile, is_rvalue}) == kRankIncompat;
}

// See overload.h.
bool operator_template_refuses(SymbolTable& st, const Declaration& d, bool member,
                               const std::vector<const Node*>& args, const Scope* scope) {
    if (!d.is_template || !d.ast_node || !scope) return false;
    if (ast_helpers::has_explicit_object_parameter(*d.ast_node)) member = false;
    const std::vector<const Node*> given(args.begin() + (member ? 1 : 0), args.end());
    std::vector<NodePtr> types;
    for (const Node* a : given) {
        types.push_back(infer_operand_type(*a, st, scope, st.instance_registry()));
        if (!types.back() || tree_has_dependent_name_ref(*types.back())) return false;
    }
    if (deduction_provably_fails(st, d, given, types, scope)
        || candidate_refused_by_proof(st, &d, given, types, {&d}, scope)) return true;
    PickProbe probe;
    const PickResult pick = pick_best({&d}, given, st, scope, nullptr, st.instance_registry(), &probe);
    return !pick.concrete && !pick.template_decl && !probe.undecided && !probe.ambiguous && probe.viable == 0
        && ranker_models_the_call({&d}, given, types, st, scope, [](const Declaration*) { return false; });
}

// #2872 — an expression `declval<T>()` stands for, as the ranker reads
// it: `static_cast<T&&>(…)`, so `T&` is an lvalue and `T` / `T&&` an
// xvalue ([declval]). The cast's operand is never read.
NodePtr declval_expression(const Node& type) {
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::NamedCast;
    cast->keyword_id = KeywordId::StaticCast;
    if (type.kind == NodeKind::ReferenceType) {
        cast->children.push_back(deep_copy(type));
    } else {
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = PunctuatorId::LogicalAnd;
        ref->children.push_back(deep_copy(type));
        cast->children.push_back(std::move(ref));
    }
    auto operand = std::make_unique<Node>();
    operand->kind = NodeKind::NullPtrLit;
    cast->children.push_back(std::move(operand));
    return cast;
}

// One class subobject member lookup reached ([class.member.lookup]/3):
// the class that declares the name, and the base path from the last
// virtual edge on, which is what tells two subobjects of one class apart.
struct MemberSubobject {
    const Declaration* cls = nullptr;
    std::vector<const Declaration*> path;
    bool through_virtual = false;
    bool accessible = true;
    const std::vector<Declaration*>* members = nullptr;
};

// The subobjects of `cls` whose class declares `name`, with those a
// more derived one hides removed ([class.member.lookup]/4-7): more than
// one left is an ambiguous lookup. False when a class on the way is not
// readable yet.
static bool find_member_subobjects(const Declaration* cls, std::string_view name,
                                   SymbolTable& st,
                                   std::vector<MemberSubobject>& out) {
    const InstanceRegistry* registry = st.instance_registry();
    auto visit = [&](auto& self, const Declaration* c,
                     std::vector<const Declaration*>& chain, bool through_virtual,
                     bool accessible, int depth) -> bool {
        const Scope* cs = c && depth <= 32 ? class_scope_of(*c) : nullptr;
        if (!cs) return false;
        if (const auto* hit = cs->find_direct(name)) {
            for (MemberSubobject& seen : out) {
                if (seen.path == chain) {
                    seen.accessible = seen.accessible || accessible;
                    return true;
                }
            }
            out.push_back({c, chain, through_virtual, accessible, hit});
            return true;
        }
        const auto bases = concrete_member_bases(c, st, registry);
        const auto facts = semantics::base_specifier_facts(c);
        for (std::size_t i = 0; i < bases.size(); ++i) {
            const bool is_virtual = i < facts.size() && facts[i].is_virtual;
            const bool is_public = i >= facts.size() || facts[i].is_public;
            std::vector<const Declaration*> next;
            if (!is_virtual) next = chain;
            next.push_back(bases[i]);
            if (!self(self, bases[i], next, through_virtual || is_virtual,
                      accessible && is_public, depth + 1)) {
                return false;
            }
        }
        return true;
    };
    std::vector<const Declaration*> chain{cls};
    if (!visit(visit, cls, chain, false, true, 0)) return false;
    // A subobject below a virtual base `v` is hidden by one whose class
    // has that same `v` as a virtual base.
    auto has_virtual_base = [&](auto& self, const Declaration* c,
                                const Declaration* v, int depth) -> bool {
        if (!c || depth > 32) return false;
        const auto bases = concrete_member_bases(c, st, registry);
        const auto facts = semantics::base_specifier_facts(c);
        for (std::size_t i = 0; i < bases.size(); ++i) {
            if (bases[i] == v && i < facts.size() && facts[i].is_virtual) return true;
            if (self(self, bases[i], v, depth + 1)) return true;
        }
        return false;
    };
    for (std::size_t i = 0; i < out.size();) {
        bool hidden = false;
        for (std::size_t j = 0; out[i].through_virtual && !hidden && j < out.size(); ++j) {
            hidden = j != i && has_virtual_base(has_virtual_base, out[j].cls,
                                                out[i].path.front(), 0);
        }
        if (hidden) out.erase(out.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    }
    return true;
}

namespace {

// The built-in candidates of an operator expression that its operands reach ([over.match.oper]/3.3).
struct BuiltInRivals {
    std::vector<std::vector<NodePtr>> parameters;   // the sequences point into them
    std::vector<std::vector<ArgumentSequence>> sequences;
};

// Is the parameter list of `d`, no member and no template, `parameters`? Such a function hides that built-in candidate
// (/3.3.4). Only an enumeration can be named in both.
bool hides_built_in(const CallCandidate& c, const std::vector<NodePtr>& parameters, SymbolTable& st) {
    if (c.of_object || c.decl->is_template || param_count(*c.decl) != static_cast<int>(parameters.size())) return false;
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        const Node* const own = param_type_at(*c.decl, static_cast<int>(c.reversed ? parameters.size() - 1 - i : i));
        const Declaration* const e = own ? enum_decl_of_type_node(own, false, st, c.decl->owning_scope) : nullptr;
        if (!e || e != enum_decl_of_type_node(parameters[i].get(), false, st, c.decl->owning_scope)) return false;
    }
    return true;
}

// None: a conversion or the set is not known.
std::optional<BuiltInRivals> built_in_rivals(const Node& e, const OperatorUse& use, const std::vector<NodePtr>& types,
                                             const std::vector<CallCandidate>& functions, SymbolTable& st, const Scope* scope) {
    if (use.name == "operator()" || use.name == "operator->" || use.name == "operator->*") return std::nullopt;
    auto parameters = built_in_candidate_types(e, types, st, scope);
    if (!parameters) return std::nullopt;
    BuiltInRivals out;
    for (std::vector<NodePtr>& p : *parameters) {
        if (std::any_of(functions.begin(), functions.end(), [&](const CallCandidate& c) { return hides_built_in(c, p, st); })) continue;
        std::vector<ArgumentSequence> all;
        for (std::size_t i = 0; i < p.size(); ++i) {
            all.push_back(argument_sequence(*use.operands[i], *types[i], *p[i], st, scope, scope));
            if (all.back().standard.state == StandardSequence::State::Unknown) return std::nullopt;
            if (all.back().standard.state != StandardSequence::State::Viable) break;
        }
        if (all.size() != p.size() || all.back().standard.state != StandardSequence::State::Viable) {
            // `!x` and `x && y` convert their operands contextually, by an `explicit operator bool` too.
            if (use.name == "operator!" || use.name == "operator&&" || use.name == "operator||") return std::nullopt;
            continue;
        }
        out.parameters.push_back(std::move(p));
        out.sequences.push_back(std::move(all));
    }
    return out;
}

// [over.match.best.general]/2.1: -1 where `a` is better, 1 where `b` is, 0 where each is for some operand, and none where
// all operands are converted alike.
std::optional<int> compare_operand_sequences(const std::vector<ArgumentSequence>& a, const std::vector<ArgumentSequence>& b,
                                             SymbolTable& st) {
    bool better = false, worse = false;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        const int order = compare_argument_sequences(a[i], b[i], st);
        better |= order < 0;
        worse |= order > 0;
    }
    if (!better && !worse) return std::nullopt;
    return better && worse ? 0 : better ? -1 : 1;
}

}  // namespace

// See overload.h.
OperatorChoice choose_operator(const Node& e, SymbolTable& st, const Scope* scope, const Node* definition_point) {
    const InstanceRegistry* const registry = st.instance_registry();
    const OperatorChoice unknown{};
    OperatorChoice ill_formed;
    ill_formed.ill_formed = true;
    OperatorChoice ambiguous = ill_formed;
    ambiguous.ambiguous = true;
    // This is a question, not the verdict on a call: the reasons that explain a refusal of the ranker are no proofs here.
    struct Unrecorded {
        bool prev = std::exchange(g_record_unviable, false);
        ~Unrecorded() { g_record_unviable = prev; }
    } unrecorded;
    OperatorUse use;
    if (!read_operator_use(e, st, scope, use)) return unknown;
    std::vector<NodePtr> types;
    std::vector<TypeShape> shapes;
    bool user_type = false, reaches_built_in = !use.builtin_fallback;
    const bool takes_null = use.name == "operator==" || use.name == "operator!=" || use.name == "operator!"
        || use.name == "operator&&" || use.name == "operator||" || use.name == "operator()";
    for (const Node* const a : use.operands) {
        if (a->kind == NodeKind::InitList) return unknown;   // it has no type, whatever class `auto x = {1, 2};` would make
        types.push_back(infer_operand_type(*a, st, scope, registry));
        if (!types.back() || tree_has_dependent_name_ref(*types.back())) return unknown;
        const Node& t = *types.back();
        const std::optional<TypeShape> shape = type_shape(
            t.kind == NodeKind::ReferenceType && !t.children.empty() ? *t.children[0] : t, st, scope);
        shapes.push_back(shape ? *shape : TypeShape{});
        user_type |= shape && shape->levels.size() == 1 && shape->named;
        // The arguments of a call are for the function that the object converts to ([over.call.object]/2).
        if (use.name != "operator()" || a == use.operands.front())
            reaches_built_in = reaches_built_in && !type_reaches_no_builtin_operator(st, t, scope, takes_null, /*implicitly=*/true);
    }
    if (!user_type) return unknown;   // [over.match.oper]/1
    std::vector<CallCandidate> candidates;
    bool ambiguous_lookup = false;
    const auto add = [&](const std::string& name, bool rewritten, bool reversed) {
        std::vector<const Node*> operands = use.operands;
        if (reversed) std::reverse(operands.begin(), operands.end());
        OperatorCandidates c = operator_candidates(st, operands, scope, name, registry, definition_point);
        if (!c.complete) return false;
        if (rewritten && name == "operator==") keep_rewrite_targets(c, *operands[0], st, scope, registry);
        // `!=` or `<` beside a defaulted `==` or `<=>` is no function of the program: the rewritten
        // candidate stands for it.
        const auto is_candidate = [&](const Declaration* d) {
            return !use.comparison || rewritten || name == "operator==" || !d || !is_derived_comparison(*d); };
        if (!c.members.empty()) {
            // The members of a base that one of the class itself hides are no candidates.
            const Declaration* const cls = class_instance_for_type(*types[reversed ? types.size() - 1 : 0], st, scope, registry);
            std::vector<MemberSubobject> found;
            if (!cls || !find_member_subobjects(cls, name, st, found)) return false;
            if (found.size() != 1 || !found[0].members) {
                ambiguous_lookup |= !reversed && found.size() > 1;   // [class.member.lookup]/6
                return false;
            }
            for (const Declaration* d : *found[0].members) {
                if (std::find(c.members.begin(), c.members.end(), d) == c.members.end()) {
                    if (d && d->kind == DeclKind::Function && ast_helpers::has_explicit_object_parameter(*d->ast_node)) continue;
                    if (rewritten && name == "operator==") continue;   // no target of a rewrite
                    return false;
                }
                if (is_candidate(d)) candidates.push_back({d, true, rewritten, reversed});
            }
        }
        for (const Declaration* d : c.non_members)
            if (is_candidate(d)) candidates.push_back({d, false, rewritten, reversed});
        return true;
    };
    if (!add(use.name, false, false)) return ambiguous_lookup ? ill_formed : unknown;
    if (use.comparison) {
        if (use.name == "operator==" || use.name == "operator<=>") {
            if (!add(use.name, true, true)) return unknown;
        }
        for (const std::string& op : use.rewritten)
            if (!add(op, true, false) || !add(op, true, true)) return unknown;
    }
    if (candidates.empty()) {
        OperatorChoice none;
        none.built_in = reaches_built_in;
        return none;
    }
    UnevaluatedOperandScope unevaluated(scope);
    const auto refused = [&](const CallCandidate& c) {
        std::vector<const Node*> given = use.operands;
        std::vector<NodePtr> given_types;
        for (const NodePtr& t : types) given_types.push_back(deep_copy(*t));
        if (c.reversed) {
            std::reverse(given.begin(), given.end());
            std::reverse(given_types.begin(), given_types.end());
        }
        if (c.of_object) {
            given.erase(given.begin());
            given_types.erase(given_types.begin());
        }
        return (!param_list_has_pack(*c.decl) && !decl_has_c_ellipsis(*c.decl) && use.name != "operator()"
                && param_count(*c.decl) != static_cast<int>(given.size()))
            || (!given.empty()
                && (deduction_provably_fails(st, *c.decl, given, given_types, scope)
                    || candidate_refused_by_proof(st, c.decl, given, given_types, {c.decl}, scope)));
    };
    RankedCandidates ranked;
    const bool tie = candidates_tie(st, candidates, nullptr, use.operands, types, scope, refused, nullptr, nullptr, &ranked);
    // A built-in operator takes a class by a conversion function alone, and an enumeration by a
    // promotion: it is no better than a function that takes that operand as it is.
    const auto beats_built_in = [&](const std::vector<ArgumentSequence>& sequences) {
        for (std::size_t i = 0; i < shapes.size(); ++i) {
            if (shapes[i].levels.size() == 1 && shapes[i].named && !sequences[i].conversion
                && (shapes[i].is_class || (sequences[i].standard.identity && !use.comparison))) return true;
        }
        return false;
    };
    // `best` of the viable functions, or none where they tie, and the built-in candidates: which one is better than all?
    const auto among_built_in = [&](std::size_t best_function) -> OperatorChoice {
        const std::optional<BuiltInRivals> rivals = built_in_rivals(e, use, types, candidates, st, scope);
        if (!rivals) return unknown;
        const auto& built_in = rivals->sequences;
        for (std::size_t b = 0; b < built_in.size(); ++b) {
            bool best = true;
            for (std::size_t other = 0; best && other < built_in.size(); ++other)
                best = other == b || compare_operand_sequences(built_in[b], built_in[other], st) == -1;
            for (std::size_t u = 0; best && u < ranked.viable.size(); ++u) {
                const auto order = compare_operand_sequences(built_in[b], ranked.sequences[u], st);
                // No template is as good as a candidate that is none (/2.5), and no rewritten one as good as another (/2.8).
                best = order == -1 || (!order && (ranked.viable[u].decl->is_template || ranked.viable[u].rewritten));
            }
            if (!best) continue;
            if (std::any_of(built_in[b].begin(), built_in[b].end(), [](const ArgumentSequence& a) {
                    return a.ambiguous || a.deleted; })) return ill_formed;
            OperatorChoice out;
            out.built_in = true;
            return out;
        }
        if (best_function != SIZE_MAX
            && std::all_of(built_in.begin(), built_in.end(), [&](const std::vector<ArgumentSequence>& b) {
                   return compare_operand_sequences(ranked.sequences[best_function], b, st) == -1; })) {
            OperatorChoice out;
            out.function = ranked.viable[best_function].decl;
            return out;
        }
        return ambiguous;
    };
    if (tie) {
        if (!reaches_built_in || std::any_of(ranked.sequences.begin(), ranked.sequences.end(), beats_built_in)) return ambiguous;
        return among_built_in(SIZE_MAX);
    }
    if (ranked.none) {
        if (!reaches_built_in && !use.builtin_fallback) return ill_formed;
        OperatorChoice built_in;
        built_in.built_in = built_in.none_viable = true;
        return built_in;
    }
    if (ranked.best == SIZE_MAX) return unknown;
    const std::vector<ArgumentSequence>& best = ranked.sequences[ranked.best];
    // Each class goes to a built-in operator by a conversion function: `Derived` to `Base&` is better than that.
    bool best_at_each = beats_built_in(best);
    for (std::size_t i = 0; i < best.size(); ++i)
        best_at_each = best_at_each && !best[i].conversion
            && (best[i].standard.identity || (shapes[i].levels.size() == 1 && shapes[i].is_class));
    if (reaches_built_in && !best_at_each) {
        const OperatorChoice choice = among_built_in(ranked.best);
        if (!choice.function) return choice;
    }
    const Declaration* const chosen = ranked.viable[ranked.best].decl;
    if (decl_is_deleted(chosen) || (use.comparison && defaulted_comparison_is_deleted(*chosen, st))) return ill_formed;
    OperatorChoice out;
    out.function = chosen;
    out.member = ranked.viable[ranked.best].of_object;
    out.rewritten = ranked.viable[ranked.best].rewritten;
    out.reversed = ranked.viable[ranked.best].reversed;
    return out;
}

// #2872 — see overload.h.
CallOperatorPick pick_call_operator_of_type(
        const Node& object_type, const std::vector<const Node*>& arg_types,
        SymbolTable& st, const Scope* scope, std::string_view op,
        const std::vector<const Node*>* expressions) {
    CallOperatorPick out;
    const InstanceRegistry* registry = st.instance_registry();
    const NodePtr object = declval_expression(object_type);
    const Node& core = strip_cv_ref(*object->children[0]);
    const Declaration* cls = class_instance_for_type(core, st, scope, registry);
    std::vector<MemberSubobject> found;
    if (!cls || cls->is_template || cls->template_decl_node
        || !find_member_subobjects(cls, op, st, found)) {
        out.kind = CallOperatorPick::Undecided;
        return out;
    }
    auto function_of = [](const Declaration* d) -> const Node* {
        const Node* fn = d ? d->ast_node.get() : nullptr;
        return fn && fn->kind == NodeKind::TemplateDecl ? template_wrapped_decl(*fn) : fn;
    };
    std::vector<const Declaration*> ops;
    if (!found.empty()) {
        ops.assign(found[0].members->begin(), found[0].members->end());
        // [class.member.lookup]/6, /11: two subobjects are ambiguous,
        // unless they are of one class and the members are static.
        bool accessible = found[0].accessible;
        for (std::size_t i = 1; i < found.size(); ++i) {
            if (found[i].cls != found[0].cls) return out;
            accessible = accessible || found[i].accessible;
        }
        if (found.size() > 1) {
            for (const Declaration* d : ops) {
                if (!d || !d->is_static_member) return out;
            }
        }
        // [class.access.base]/5: the member named in `cls` is accessible
        // only along a public path.
        if (!accessible) {
            out.barred = true;
            return out;
        }
    }
    std::size_t explicit_objects = 0;
    for (const Declaration* d : ops) {
        const Node* fn = function_of(d);
        if (fn && ast_helpers::has_explicit_object_parameter(*fn)) ++explicit_objects;
    }
    // An explicit object parameter takes the object as an ordinary first
    // argument ([over.match.funcs.general]/3); the picker does not rank it
    // beside an implicit one.
    if (explicit_objects && explicit_objects != ops.size()) {
        out.kind = CallOperatorPick::Undecided;
        return out;
    }
    UnevaluatedOperandScope unevaluated(const_cast<Scope*>(scope));
    ObjectArg object_arg;
    const bool object_known = !explicit_objects
        && expression_object_arg(*object, scope, object_arg, &st);
    auto collect_conversions = [&]() {
        std::vector<const Declaration*> todo{cls};
        std::vector<std::string_view> named;
        for (std::size_t i = 0; i < todo.size() && i < 64; ++i) {
            const Scope* cs = class_scope_of(*todo[i]);
            if (!cs) continue;
            const std::vector<std::string_view> hidden = named;
            for (const Declaration* d : declarations_in_order(*cs, "operator ")) {
                // A conversion function hides one to the same type in a
                // base ([class.conv.fct]/6).
                if (std::find(hidden.begin(), hidden.end(), d->name) != hidden.end()) continue;
                named.push_back(d->name);
                const Node* conversion = function_of(d);
                if (d->kind != DeclKind::Function
                    || d->is_explicit || !conversion || decl_is_deleted(d)
                    || d->access == Declaration::Access::Private
                    || d->access == Declaration::Access::Protected
                    || conversion->children.empty()
                    || !conversion->children[0]
                    || (object_known
                        && object_param_rank(*d, object_arg) == kRankIncompat)
                    || conversion_refused(*d, st)) {
                    continue;
                }
                bool undecided = false;
                const bool nothrow = !d->is_template
                    && function_is_nothrow(*conversion, st, d->owning_scope,
                                           &undecided);
                out.conversions.push_back({deep_copy(*conversion->children[0]),
                                           nothrow && !undecided, d->is_template, d});
            }
            // A closure converts to a pointer to a function with the parameters of its `operator()`.
            const Declaration* const own =
                verdict_is_closure_class(todo[i]) ? closure_call_operator(*todo[i]) : nullptr;
            if (own && std::find(ops.begin(), ops.end(), own) == ops.end())
                if (NodePtr pointer = closure_pointer_type(*named_class(*todo[i], core), core, st, scope, registry))
                    out.conversions.push_back({std::move(pointer), true, false, own});
            const auto bases = concrete_member_bases(todo[i], st, registry);
            const auto facts = semantics::base_specifier_facts(todo[i]);
            for (std::size_t k = 0; k < bases.size(); ++k) {
                if (bases[k] && (k >= facts.size() || facts[k].is_public)
                    && std::find(todo.begin(), todo.end(), bases[k]) == todo.end()) {
                    todo.push_back(bases[k]);
                }
            }
        }
    };
    if (ops.empty()) {
        out.kind = CallOperatorPick::NoOperator;
        collect_conversions();
        return out;
    }
    std::vector<NodePtr> owned;
    std::vector<const Node*> args;
    if (explicit_objects) args.push_back(object.get());
    for (const Node* t : arg_types) {
        owned.push_back(declval_expression(*t));
        args.push_back(owned.back().get());
    }
    if (expressions) args.insert(args.end(), expressions->begin(), expressions->end());
    PickProbe probe;
    const PickResult pick = pick_best(ops, args, st, scope, nullptr, registry,
                                      &probe, object_known ? &object_arg : nullptr);
    const Declaration* winner = pick.concrete ? pick.concrete : pick.template_decl;
    if (!winner) {
        out.kind = probe.undecided || probe.constraint_undecided ? CallOperatorPick::Undecided
                                                                 : CallOperatorPick::None;
        if (!probe.ambiguous) collect_conversions();
        return out;
    }
    // A member a using-declaration brought into the class has that
    // declaration's access ([namespace.udecl]/16), not the one it was
    // declared with.
    const Scope* home = winner->owning_scope;
    while (home && home->kind != ScopeKind::Class) home = home->parent;
    const bool republished = !home || home->owning_decl != found[0].cls;
    const bool deleted = decl_is_deleted(winner);
    if (deleted || (!republished && (winner->access == Declaration::Access::Private
                                     || winner->access == Declaration::Access::Protected))) {
        out.barred = !deleted;
        return out;
    }
    // The picker ranks the object parameter between viable candidates;
    // a lone one that cannot take the object at all is not viable
    // ([over.match.funcs.general]/4-5).
    const Node* fn = function_of(winner);
    if (!fn) {
        out.kind = CallOperatorPick::Undecided;
        return out;
    }
    if (object_known && object_param_rank(*winner, object_arg) == kRankIncompat) {
        return out;
    }
    out.kind = CallOperatorPick::Winner;
    // The type a parameter declared `type` has in the selected function;
    // `element`: of a pack's element, each pack the pattern names read
    // at that position.
    auto spelled = [&](const Node& type, std::optional<std::size_t> element) -> NodePtr {
        if (pick.concrete) return element ? nullptr : deep_copy(type);
        SubstitutionMap mapping = pick.template_mapping;
        SubstitutionPackMap packs;
        for (const auto& [name, elements] : pick.template_pack_mapping) {
            if (!element) {
                packs.emplace(name, elements);
            } else if (*element < elements.size() && elements[*element]) {
                mapping[name] = elements[*element];
            }
        }
        SubstitutionResult sub = substitute(type, mapping, packs, st.target_info());
        return sub.ok && sub.tree && !tree_has_dependent_name_ref(*sub.tree)
            ? std::move(sub.tree) : nullptr;
    };
    const Node* params = nullptr;
    for (const auto& c : fn->children) {
        if (c && c->kind == NodeKind::ParamList) { params = c.get(); break; }
    }
    const std::size_t count = params ? params->children.size() : 0;
    std::size_t i = 0;   // into `args`
    for (std::size_t p = 0; p < count; ++p) {
        const Node* param = params->children[p].get();
        if (!param || param->kind != NodeKind::ParamDecl || param->children.empty()
            || !param->children[0]) {
            break;
        }
        if (param->is_pack) {
            // A trailing pack takes every argument left.
            if (p + 1 != count) break;
            const Node* pattern = param->children[0].get();
            if (pattern->kind == NodeKind::PackExpansion && !pattern->children.empty()
                && pattern->children[0]) {
                pattern = pattern->children[0].get();
            }
            for (std::size_t k = 0; i < args.size(); ++i, ++k) {
                out.params.push_back(spelled(*pattern, k));
            }
            break;
        }
        if (i < args.size()) {
            NodePtr type = spelled(*param->children[0], std::nullopt);
            if (explicit_objects && i == 0) out.object_param = std::move(type);
            else out.params.push_back(std::move(type));
            ++i;
        }
    }
    out.params.resize(arg_types.size());
    if (!fn->children.empty() && fn->children[0]
        && !type_contains_auto_anchor(*fn->children[0])) {
        out.result = spelled(*fn->children[0], std::nullopt);
    }
    out.nothrow = call_is_nothrow(
        *fn, args.size() - (explicit_objects ? 1 : 0), st, winner->owning_scope, &out.nothrow_undecided,
        pick.concrete ? nullptr : &pick.template_mapping,
        pick.concrete ? nullptr : &pick.template_pack_mapping);
    return out;
}

// See overload.h.
bool constraints_refuse(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope) {
    return candidate_substitution_fails(st, &d, args, scope);
}

// See overload.h.
bool conversion_refused(const Declaration& d, SymbolTable& st) {
    return !d.is_template && d.associated_constraints() && constraints_refuse(d, {}, st, d.owning_scope);
}

// See overload.h.
bool function_type_refuses(const Node& type, std::vector<const Node*> args, const std::vector<NodePtr>& arg_types,
                           SymbolTable& st, const Scope* scope, const Scope* home) {
    const Node* const function = w73_over_over::target_function_type(&type, st, home, st.instance_registry());
    const Node* result = nullptr;
    std::vector<const Node*> params;
    if (!function || args.size() != arg_types.size()
        || !w73_over_over::split_function_type(*function, result, params)) return false;
    if (args.size() < params.size()
        || (args.size() > params.size() && !w73_over_over::has_c_ellipsis(*function, 1))) return true;
    Declaration like;
    like.name = "call";
    like.ast_node = function;
    like.owning_scope = const_cast<Scope*>(home);
    std::vector<NodePtr> spelled, given;
    for (std::size_t i = 0; i < params.size(); ++i) {
        spelled.push_back(deep_copy(*params[i]));
        given.push_back(arg_types[i] ? deep_copy(*arg_types[i]) : nullptr);
    }
    args.resize(params.size());
    if (signature_refused(like, std::move(spelled), args, given, st, scope)) return true;
    // A reference to a class and an object of another class: is there a conversion ([over.match.copy], [over.match.ref])?
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* const p = args[i] && given[i] ? peel_type_alias_chain(params[i], st, home, st.instance_registry()) : nullptr;
        if (!p || p->kind != NodeKind::ReferenceType) continue;
        const Declaration* const to = class_decl_for_type(strip_cv_ref(*p), st, home, st.instance_registry());
        const Declaration* const from = class_decl_for_type(strip_cv_ref(*given[i]), st, scope, st.instance_registry());
        if (!to || !from || to == from) continue;
        const NodePtr source = probed_operand_type(*args[i], st, scope);
        bool undecided = false;
        if (source && !can_construct_type(*params[i], {source.get()}, st, home, false, false, /*copy_init=*/true, &undecided)
            && !undecided) return true;
    }
    return false;
}

// See overload.h.
const Declaration* conversion_for_object_call(const Node& object, const Node& args, SymbolTable& st,
                                              const Scope* scope, const InstanceRegistry* registry) {
    if (args.kind != NodeKind::ArgList) return nullptr;
    NodePtr type = infer_operand_type(object, st, scope, registry);
    if (!type) return nullptr;
    const Node& core = strip_cv_ref(*type);
    if (core.kind != NodeKind::NameRef && core.kind != NodeKind::TemplateId
        && core.kind != NodeKind::QualifiedName) return nullptr;
    const Declaration* const cls = class_instance_for_type(core, st, scope, registry);
    if (!cls || cls->is_template || verdict_is_closure_class(cls)
        || class_has_no_conversion_function(*cls, 0, &st, registry)) return nullptr;
    std::vector<const Node*> given;
    for (const auto& a : args.children) {
        if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
        given.push_back(a.get());
    }
    if (type->kind != NodeKind::ReferenceType
        && arg_category(object, type.get(), st, scope) == refbind::Category::LValue) {
        auto lvalue = std::make_unique<Node>();
        lvalue->kind = NodeKind::ReferenceType;
        lvalue->punct_id = PunctuatorId::Amp;
        lvalue->children.push_back(std::move(type));
        type = std::move(lvalue);
    }
    const CallOperatorPick pick =
        pick_call_operator_of_type(*type, {}, st, scope, "operator()", &given);
    if (pick.kind != CallOperatorPick::None && pick.kind != CallOperatorPick::NoOperator) return nullptr;
    // A function of the parameters of the one converted to, for each candidate.
    std::vector<NodePtr> trees;
    std::vector<std::unique_ptr<Declaration>> functions;
    std::vector<const Declaration*> candidates, converted_by;
    for (const CallOperatorPick::Conversion& c : pick.conversions) {
        const Scope* const in = c.function->owning_scope;
        const Node* t = peel_type_alias_chain(c.type.get(), st, in, registry);
        if (t && t->kind == NodeKind::ReferenceType && !t->children.empty())
            t = peel_type_alias_chain(t->children[0].get(), st, in, registry);
        if (t && t->kind == NodeKind::QualifiedType && !t->children.empty())
            t = peel_type_alias_chain(t->children[0].get(), st, in, registry);
        if (t && t->kind == NodeKind::PointerType && !t->children.empty())
            t = peel_type_alias_chain(t->children[0].get(), st, in, registry);
        if (!t || t->kind != NodeKind::FunctionType || t->children.size() < 2 || !t->children[0]
            || !t->children[1] || t->children[1]->kind != NodeKind::ParamList) continue;
        if (c.is_template) return nullptr;
        auto f = std::make_unique<Node>();
        f->kind = NodeKind::FuncDecl;
        f->start_loc = t->start_loc;
        f->end_loc = t->end_loc;
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = c.function->name;
        f->children.push_back(deep_copy(*t->children[0]));
        f->children.push_back(std::move(name));
        f->children.push_back(deep_copy(*t->children[1]));
        auto d = std::make_unique<Declaration>();
        d->name = c.function->name;
        d->kind = DeclKind::Function;
        d->owning_scope = const_cast<Scope*>(in);
        d->ast_node = f.get();
        candidates.push_back(d.get());
        converted_by.push_back(c.function);
        trees.push_back(std::move(f));
        functions.push_back(std::move(d));
    }
    if (candidates.empty()) return nullptr;
    const PickResult best = pick_best(candidates, given, st, scope, nullptr, registry);
    for (std::size_t i = 0; best.concrete && i < candidates.size(); ++i)
        if (candidates[i] == best.concrete) return converted_by[i];
    return nullptr;
}

NodePtr call_of_conversion_function(NodePtr object, const Declaration& f) {
    const auto start = object->start_loc;
    const auto end = object->end_loc;
    const auto at = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = start;
        n->end_loc = end;
        return n;
    };
    // The function that a closure converts to does what its `operator()` does. A class derived from the
    // closure can have an `operator()` of its own, so the closure itself is called: a copy of it for a
    // `mutable` one, which a constant object converts to a function as well.
    if (const Declaration* const closure =
            f.name == "operator()" && f.owning_scope ? f.owning_scope->owning_decl : nullptr) {
        NodePtr to = add_cv_wrappers(named_class(*closure, *object), f.is_const_method ? kCvConst : 0u);
        if (f.is_const_method) {
            auto reference = at(NodeKind::ReferenceType);
            reference->punct_id = PunctuatorId::Amp;
            reference->children.push_back(std::move(to));
            to = std::move(reference);
        }
        auto cast = at(NodeKind::NamedCast);
        cast->keyword_id = KeywordId::StaticCast;
        cast->tu_order = object->tu_order;
        cast->children.push_back(std::move(to));
        cast->children.push_back(std::move(object));
        return cast;
    }
    auto name = at(NodeKind::NameRef);
    name->text = f.name;
    name->resolved_decl = &f;
    auto access = at(NodeKind::MemberAccess);
    access->punct_id = PunctuatorId::Dot;
    access->tu_order = object->tu_order;
    access->children.push_back(std::move(object));
    access->children.push_back(std::move(name));
    auto call = at(NodeKind::CallExpr);
    call->resolved_decl = &f;
    call->children.push_back(std::move(access));
    call->children.push_back(at(NodeKind::ArgList));
    return call;
}

// #2790 — see overload.h. The callee's TYPE alone decides: no argument
// list makes a non-callable object callable. A callee that is a NAME
// counts only when it names a variable (a function name or an overload
// set is `call_provably_has_no_viable_candidate`'s question, a type
// name is a functional cast); a member access is the member-call
// shape. Everything this cannot read is "unknown".
bool object_call_provably_ill_formed(SymbolTable& st, const Node& call,
                                     const Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0]) {
        return false;
    }
    const Node* callee = call.children[0].get();
    while (callee->kind == NodeKind::ParenExpr && callee->children.size() == 1
           && callee->children[0]) {
        callee = callee->children[0].get();
    }
    // (`[]<class U>(X<U>) { }`: what it names are parameters of its own.)
    if (callee->kind != NodeKind::LambdaExpr && (callee->is_dependent || tree_has_dependent_name_ref(*callee))) {
        return false;
    }
    // Overload resolution has pinned the name to the call operator it chose.
    NodePtr object_name;
    if (callee->kind == NodeKind::NameRef && callee->resolved_decl
        && callee->resolved_decl->kind == DeclKind::Function
        && callee->text != callee->resolved_decl->name
        && callee->resolved_decl->name.find("operator()") != std::string_view::npos) {
        object_name = deep_copy(*callee);
        object_name->resolved_decl = nullptr;
        callee = object_name.get();
    }
    const Declaration* named = nullptr;
    if (!callee_is_object(st, *callee, scope, &named)) return false;
    if (callee->kind == NodeKind::QualifiedName && !callee->resolved_decl && !callee->children.back()->resolved_decl) {
        object_name = deep_copy(*callee);   // `X<A>::f`, not pinned yet
        object_name->children.back()->resolved_decl = const_cast<Declaration*>(named);
        callee = object_name.get();
    }
    const InstanceRegistry* registry = st.instance_registry();
    NodePtr t = infer_operand_type(*callee, st, scope, registry);
    if (!t || tree_has_dependent_name_ref(*t) || type_contains_auto_anchor(*t)) {
        return false;
    }
    auto peel = [&](const Node* v) -> const Node* {
        for (int hops = 0; v && hops < 16; ++hops) {
            while (v && (v->kind == NodeKind::ReferenceType
                         || v->kind == NodeKind::QualifiedType)) {
                v = v->children.empty() ? nullptr : v->children[0].get();
            }
            if (!v || (v->kind != NodeKind::NameRef
                       && v->kind != NodeKind::QualifiedName
                       && v->kind != NodeKind::TemplateId)) {
                return v;
            }
            const Node* pv = peel_type_alias_chain(v, st, scope, registry);
            if (!pv || pv == v) return v;
            v = pv;
        }
        return nullptr;
    };
    // A complete, non-template, non-closure class with no `operator()`
    // and no conversion function to a function ([over.call.object]/2) in
    // itself or any base (every base resolved:
    // `class_has_no_conversion_function` checks that too).
    ConversionTarget to_function{*t, st, scope};
    to_function.function = true;
    auto class_has_nothing_to_call = [&](const Declaration* cls) -> bool {
        if (!cls || cls->kind != DeclKind::Type || cls->is_template
            || cls->template_decl_node || !cls->ast_node
            || cls->ast_node->kind != NodeKind::ClassDecl
            || verdict_is_closure_class(cls)
            || class_has_unfolded_operator_member(cls)
            || !class_has_no_conversion_function(*cls, 0, &st, registry, &to_function)) {
            return false;
        }
        std::vector<const Declaration*> todo{cls};
        std::vector<const Declaration*> seen;
        while (!todo.empty()) {
            const Declaration* c = todo.back();
            todo.pop_back();
            if (!c) return false;
            if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            if (seen.size() >= 64) return false;
            seen.push_back(c);
            if (c->is_template || c->template_decl_node) return false;
            const Scope* cs = class_scope_of(*c);
            if (!cs) return false;
            if (const auto* hit = cs->find_direct("operator()")) {
                if (!hit->empty()) return false;
            }
            for (const Declaration* b : concrete_member_bases(c, st, registry)) {
                todo.push_back(b);
            }
        }
        return true;
    };
    // An enumeration, named by the type's own pin or its last component.
    auto names_enum = [](const Node* v) -> bool {
        const Declaration* d = v->resolved_decl;
        if (!d && v->kind == NodeKind::QualifiedName && !v->children.empty()
            && v->children.back()) {
            d = v->children.back()->resolved_decl;
        }
        return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl;
    };
    // An object, a pointer to it or an array of it: never a function.
    auto names_object_type = [&](const Node* v) -> bool {
        if (!v) return false;
        if (v->kind == NodeKind::BuiltinType) {
            return v->keyword_id != KeywordId::Auto;
        }
        if (v->kind == NodeKind::PointerType
            || v->kind == NodeKind::MemberPointerType
            || v->kind == NodeKind::ArrayType || names_nullptr_type(*v, st, scope)) {
            return true;
        }
        if (v->kind == NodeKind::NameRef || v->kind == NodeKind::QualifiedName
            || v->kind == NodeKind::TemplateId) {
            if (names_enum(v)) return true;
            const Declaration* cls = class_decl_for_type(*v, st, scope, registry);
            return cls && cls->kind == DeclKind::Type && cls->ast_node
                && cls->ast_node->kind == NodeKind::ClassDecl;
        }
        return false;
    };
    // The arguments and their types; false when one is not known.
    std::vector<const Node*> args;
    std::vector<NodePtr> pinned;
    std::vector<NodePtr> types;
    auto read_arguments = [&](bool lists = false) -> bool {
        args.clear();
        types.clear();
        if (!call.children[1] || call.children[1]->kind != NodeKind::ArgList) return false;
        for (const NodePtr& a : call.children[1]->children) {
            if (!a || a->kind == NodeKind::PackExpansion
                || (a->kind == NodeKind::InitList && !lists) || tree_has_dependent_name_ref(*a)) {
                return false;
            }
            args.push_back(a.get());
            if (a->kind == NodeKind::InitList) {   // it has no type
                types.push_back(nullptr);
                continue;
            }
            // A parameter of the requires-expression is found by name only
            // in `scope`: pin it on a copy, as the resolver pins a use.
            if (a->kind == NodeKind::NameRef && !a->resolved_decl && scope) {
                LookupRequest req;
                req.path = {a->text};
                req.from_scope = const_cast<Scope*>(scope);
                req.kind = LookupKind::Ordinary;
                const LookupResult res = lookup(st, req);
                if (!res.is_ambiguous && res.candidates.size() == 1) {
                    pinned.push_back(deep_copy(*a));
                    pinned.back()->resolved_decl = res.candidates.front();
                    args.back() = pinned.back().get();
                }
            }
            types.push_back(infer_operand_type(*args.back(), st, scope, registry));
            if (!types.back() || tree_has_dependent_name_ref(*types.back())) {
                return false;
            }
        }
        return true;
    };
    // #892 — the class's one `operator()`, not a template, hides every base's,
    // the object converts to no function that could stand in for it, and an
    // argument cannot reach its parameter (`requires(F f, int& x) { f(x); }`
    // for a lambda taking `int&&`): the verdict an evaluated call gets.
    // Every call operator of the class is constrained and its constraints are false.
    auto constraints_refuse = [&](const Declaration* cls) -> bool {
        if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->ast_node
            || verdict_is_closure_class(cls) || class_has_unfolded_operator_member(cls)
            || !class_has_no_conversion_function(*cls, 0, &st, registry)) return false;
        const Scope* cs = class_scope_of(*cls);
        const auto* ops = cs ? cs->find_direct("operator()") : nullptr;
        if (!ops || !read_arguments()) return false;
        const std::vector<const Declaration*> found(ops->begin(), ops->end());
        return std::all_of(found.begin(), found.end(), [&](const Declaration* d) {
            return d && (instance_beside_its_template(d, found)
                         || candidate_substitution_fails(st, d, args, scope));
        });
    };
    // `x({1, 2})`: no list has a type, so the call is judged as `x.operator()({1, 2})`.
    auto operators_refuse_list = [&](const Declaration* cls) -> bool {
        const Node* const list = ast_helpers::child_at(call, 1);
        if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->ast_node || !list || list->kind != NodeKind::ArgList
            || std::none_of(list->children.begin(), list->children.end(), [](const NodePtr& a) {
                   return a && a->kind == NodeKind::InitList; })
            || class_has_unfolded_operator_member(cls)
            || !(verdict_is_closure_class(cls) || class_has_no_conversion_function(*cls, 0, &st, registry))) return false;
        const NodePtr named_call = member_operator_call(call, deep_copy(*callee), "operator()", nullptr);
        named_call->children[1] = deep_copy(*list);
        return call_provably_has_no_viable_candidate(st, *named_call, const_cast<Scope*>(scope), scope);
    };
    auto sole_operator_refuses = [&](const Declaration* cls) -> bool {
        if (!cls || cls->kind != DeclKind::Type || cls->is_template
            || !cls->ast_node || class_has_unfolded_operator_member(cls)
            || !(verdict_is_closure_class(cls)
                 || class_has_no_conversion_function(*cls, 0, &st, registry))) {
            return false;
        }
        const Scope* cs = class_scope_of(*cls);
        const auto* ops = cs ? cs->find_direct("operator()") : nullptr;
        if (!ops) return false;
        const std::vector<const Declaration*> found(ops->begin(), ops->end());
        const Declaration* op = sole_function_named(found);
        if (!op || op->is_template || op->is_deleted || !op->ast_node
            || decl_has_c_ellipsis(*op) || param_list_has_pack(*op)
            || ast_helpers::has_explicit_object_parameter(*op->ast_node)) {
            return false;
        }
        if (!read_arguments()) return false;
        std::string why;
        return candidate_provably_nonviable(*op, args, types, st, scope, why,
                                            /*ranker_refused=*/false);
    };
    const Node* v = peel(t.get());
    if (!v) return false;
    // `using L = decltype(lam);` peels to the `decltype`: read the class of
    // its operand.
    const Node* object = v;
    NodePtr denoted;
    if (v->kind == NodeKind::DecltypeExpr && v->children.size() == 1
        && v->children[0]) {
        denoted = infer_type(*v->children[0], st, scope, registry);
        object = denoted ? peel(denoted.get()) : nullptr;
    }
    if (object
        && (object->kind == NodeKind::NameRef
            || object->kind == NodeKind::QualifiedName
            || object->kind == NodeKind::TemplateId)
        && (sole_operator_refuses(
                class_decl_for_type(*object, st, scope, registry))
            || operators_refuse_list(
                class_decl_for_type(*object, st, scope, registry))
            || constraints_refuse(
                class_decl_for_type(*object, st, scope, registry)))) {
        return true;
    }
    switch (v->kind) {
    case NodeKind::BuiltinType:
        return v->keyword_id != KeywordId::Auto;
    case NodeKind::MemberPointerType:
        return true;   // `(x.*pm)(args)` alone calls one
    case NodeKind::ArrayType:
        return true;
    case NodeKind::PointerType:
        // A pointer to function is callable; a pointer to an object type
        // is not ([expr.call]/1).
        if (v->children.empty() || !v->children[0]) return false;
        if (names_object_type(peel(v->children[0].get()))) return true;
        [[fallthrough]];
    case NodeKind::FunctionType:
        // The parameters of the function type.
        if (read_arguments(/*lists=*/true)) {
            return function_type_refuses(*v, args, types, st, scope,
                                         named && named->owning_scope ? named->owning_scope : scope);
        }
        return false;
    case NodeKind::NameRef:
    case NodeKind::QualifiedName:
    case NodeKind::TemplateId: {
        if (names_enum(v)) return true;
        const Declaration* cls = class_decl_for_type(*v, st, scope, registry);
        if (closure_call_provably_not_viable(st, cls, call, scope)) return true;
        return class_has_nothing_to_call(cls);
    }
    default:
        return false;
    }
}

// #3068 — see overload.h.
bool static_cast_provably_ill_formed(SymbolTable& st, const Node& cast,
                                     const Scope* scope) {
    if (cast.kind != NodeKind::NamedCast
        || cast.keyword_id != KeywordId::StaticCast
        || cast.children.size() != 2 || !cast.children[0]
        || !cast.children[1]) {
        return false;
    }
    if (cast.is_dependent || tree_has_dependent_name_ref(cast)) return false;
    // The target: structural scalar spellings only (a name may be an
    // alias of a class, a reference or `void`).
    const Node* target = cast.children[0].get();
    while (target->kind == NodeKind::QualifiedType && !target->children.empty()
           && target->children[0]) {
        target = target->children[0].get();
    }
    switch (target->kind) {
    case NodeKind::PointerType:
    case NodeKind::MemberPointerType:
        break;
    case NodeKind::BuiltinType:
        if (target->keyword_id == KeywordId::Void
            || target->keyword_id == KeywordId::Auto) {
            return false;
        }
        break;
    default:
        return false;
    }
    const InstanceRegistry* registry = st.instance_registry();
    NodePtr t = infer_operand_type(*cast.children[1], st, scope, registry);
    if (!t || tree_has_dependent_name_ref(*t) || type_contains_auto_anchor(*t)) {
        return false;
    }
    const Node* v = t.get();
    for (int hops = 0; v && hops < 16; ++hops) {
        while (v && (v->kind == NodeKind::ReferenceType
                     || v->kind == NodeKind::QualifiedType)) {
            v = v->children.empty() ? nullptr : v->children[0].get();
        }
        if (!v || (v->kind != NodeKind::NameRef
                   && v->kind != NodeKind::QualifiedName
                   && v->kind != NodeKind::TemplateId)) {
            break;
        }
        const Node* pv = peel_type_alias_chain(v, st, scope, registry);
        if (!pv || pv == v) break;
        v = pv;
    }
    if (!v || (v->kind != NodeKind::NameRef
               && v->kind != NodeKind::QualifiedName
               && v->kind != NodeKind::TemplateId)) {
        return false;
    }
    const Declaration* cls = class_decl_for_type(*v, st, scope, registry);
    return cls && cls->kind == DeclKind::Type && !cls->is_template
        && !cls->template_decl_node && cls->ast_node
        && cls->ast_node->kind == NodeKind::ClassDecl
        && !class_has_unfolded_operator_member(cls)
        && class_has_no_conversion_function(*cls, 0, &st, registry);
}

// `X{…}` asks the constructors that take the list as a whole first ([over.match.list]/1).
bool class_may_take_a_list(const Declaration& cls, SymbolTable& st) {
    for (const Declaration* ctor : class_constructor_candidates(cls, &st)) {
        const Node* const first = ctor ? ctor_param_type_at(*ctor, 0) : nullptr;
        if (first ? initializer_list_element(*first, st, ctor->owning_scope, st.instance_registry()) != nullptr
                  : !ctor || param_count(*ctor) != 0) return true;
    }
    return false;
}

// Is `type` a class that the body of a lambda declares, or made of one, as the `operator()` of the closure class has it?
static bool names_a_class_of_a_closure(const Node& type) {
    for (const Scope* p = type.resolved_decl ? type.resolved_decl->owning_scope : nullptr; p; p = p->parent)
        if (p->kind == ScopeKind::Class && p->ast_node && is_closure_class_decl(*p->ast_node)) return true;
    return std::any_of(type.children.begin(), type.children.end(),
                       [](const NodePtr& c) { return c && names_a_class_of_a_closure(*c); });
}

static bool is_in_the_body_of_a_lambda(const Scope* scope) {
    while (scope && scope->kind != ScopeKind::Function) scope = scope->parent;
    return scope && scope->ast_node && scope->ast_node->kind == NodeKind::LambdaExpr;
}

bool overload_internal::is_of_a_copied_body(const Node& operand, SymbolTable& st, const Scope* scope) {
    if (operand.kind == NodeKind::InitList || !is_in_the_body_of_a_lambda(scope)) return false;
    const NodePtr type = infer_operand_type(operand, st, scope, st.instance_registry());
    return type && names_a_class_of_a_closure(*type);
}

// The type a trait would be asked about for the operand `e`: its type under
// `&` or `&&` for its value category. Null when either is not known, or when
// `e` is more than its type — a braced list, a null pointer constant.
NodePtr probed_operand_type(const Node& e, SymbolTable& st, const Scope* scope, bool* prvalue) {
    const Node& bare = *ast_helpers::peel_parens(&e);
    if (e.is_pack || bare.kind == NodeKind::PackExpansion || bare.kind == NodeKind::InitList) return nullptr;
    // `0` is a null pointer too, which its type does not say.
    if (bare.kind == NodeKind::IntegerLit && bare.int_value == 0) return nullptr;
    // An lvalue of an array type ([lex.string]/10); inferred is the pointer.
    if (bare.kind == NodeKind::StringLit && bare.ud_suffix.empty()) {
        if (prvalue) *prvalue = false;
        return lvalue_reference_to(string_literal_array_type(bare));
    }
    UnevaluatedOperandScope unevaluated(scope);
    NodePtr t = infer_operand_type(e, st, scope, st.instance_registry());
    if (!t || tree_has_dependent_name_ref(*t) || type_contains_auto_anchor(*t)) return nullptr;
    // The body of a lambda has a copy, the `operator()` of its closure class. A lambda inside returns an object of a class of
    // that copy, and the names of the body itself mean the class that the body declares: not comparable.
    if (is_in_the_body_of_a_lambda(scope) && names_a_class_of_a_closure(*t)) return nullptr;
    refbind::Category category = refbind::Category::Unknown;
    const auto by_return_type = [&] {
        switch (value_category::return_type_category(t.get())) {
        case value_category::OpCallCategory::LValue: category = refbind::Category::LValue; break;
        case value_category::OpCallCategory::XValue: category = refbind::Category::XValue; break;
        case value_category::OpCallCategory::PRValue: category = refbind::Category::PRValue; break;
        case value_category::OpCallCategory::Builtin: break;
        }
    };
    // An operator of a class that converts to nothing is an operator function,
    // whose return type says the category: `*i` with `int operator*()`.
    if (!bare.resolved_decl && !bare.children.empty() && bare.children[0]
        && (bare.kind == NodeKind::UnaryOp || bare.kind == NodeKind::PostfixUnaryOp
            || bare.kind == NodeKind::SubscriptExpr)) {
        const NodePtr object = infer_operand_type(*bare.children[0], st, scope, st.instance_registry());
        const Declaration* cls = object
            ? class_decl_for_type(*object, st, scope, st.instance_registry()) : nullptr;
        if (cls && !cls->is_template && cls->ast_node
            && cls->ast_node->kind == NodeKind::ClassDecl
            && class_has_no_conversion_function(*cls, 0, &st, st.instance_registry())) {
            by_return_type();
        }
    }
    // `'A'_ref` is a call.
    const bool literal_call = !bare.ud_suffix.empty() && is_value_literal(bare);
    if (literal_call) by_return_type();
    else if (is_value_literal(bare)) category = refbind::Category::PRValue;
    if (category == refbind::Category::Unknown) category = arg_category(e, t.get(), st, scope);
    // `f<int>`: an expression that names a function is an lvalue ([expr.prim.id.unqual]/3).
    if (category == refbind::Category::Unknown && t->kind == NodeKind::FunctionType) category = refbind::Category::LValue;
    // A call not resolved yet is what its return type says ([expr.call]/13). A
    // pointer may be the decayed array of an `auto&`.
    if (category == refbind::Category::Unknown && bare.kind == NodeKind::CallExpr
        && t->kind != NodeKind::PointerType) by_return_type();
    if (category == refbind::Category::Unknown) return nullptr;
    if (prvalue) *prvalue = category == refbind::Category::PRValue;
    if (t->kind == NodeKind::ReferenceType) {
        if (t->children.empty() || !t->children[0]) return nullptr;
        NodePtr referent = std::move(t->children[0]);
        t = std::move(referent);
    }
    // `const int f();`: the call is an `int` ([expr.type]/2).
    for (int hops = 0; category == refbind::Category::PRValue && hops < 16; ++hops) {
        const Node* const named = t->kind == NodeKind::QualifiedType ? t.get()
            : peel_type_alias_chain(t.get(), st, scope, st.instance_registry());
        const Node* const bare_type = named && named->kind == NodeKind::QualifiedType
            ? ast_helpers::child_at(*named, 0) : nullptr;
        if (!bare_type) break;
        const Declaration* const cls = class_decl_for_type(*bare_type, st, scope, st.instance_registry());
        if ((cls && (!cls->ast_node || cls->ast_node->kind != NodeKind::EnumDecl)) || bare_type->kind == NodeKind::ArrayType) break;
        NodePtr value = deep_copy(*bare_type);
        t = std::move(value);
    }
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = category == refbind::Category::LValue ? PunctuatorId::Amp
                                                          : PunctuatorId::LogicalAnd;
    ref->start_loc = e.start_loc;
    ref->end_loc = e.end_loc;
    ref->children.push_back(std::move(t));
    return ref;
}

// The built-in `++`, `--`, `&` and compound assignments take an lvalue ([expr.pre.incr],
// [expr.unary.op]/3, [expr.assign]/1). True when the operand is an rvalue of a built-in or
// pointer type and no operand has a type an operator function could take.
bool built_in_lvalue_operand_missing(SymbolTable& st, const Node& e, const Scope* scope) {
    using P = PunctuatorId;
    if (e.resolved_decl || e.children.empty() || !e.children[0] || e.is_dependent
        || tree_has_dependent_name_ref(e)) return false;
    const bool step = e.punct_id == P::PlusPlus || e.punct_id == P::MinusMinus;
    const auto built_in = [&](const Node& t) {
        const Node* core = view_deduced_type(t, st, scope).core;
        return core && (core->kind == NodeKind::BuiltinType || core->kind == NodeKind::PointerType);
    };
    if (e.kind == NodeKind::UnaryOp || e.kind == NodeKind::PostfixUnaryOp) {
        if (!step && !(e.kind == NodeKind::UnaryOp && e.punct_id == P::Amp)) return false;
    } else {
        if (e.kind != NodeKind::BinaryOp || e.children.size() != 2 || !e.children[1]) return false;
        switch (e.punct_id) {
        case P::PlusAssign: case P::MinusAssign: case P::StarAssign: case P::SlashAssign:
        case P::PercentAssign: case P::AmpAssign: case P::PipeAssign: case P::CaretAssign:
        case P::LeftShiftAssign: case P::RightShiftAssign: break;
        default: return false;
        }
        UnevaluatedOperandScope unevaluated(scope);
        const NodePtr right = infer_operand_type(*e.children[1], st, scope, st.instance_registry());
        if (!right || !built_in(*right)) return false;
    }
    const NodePtr operand = probed_operand_type(*e.children[0], st, scope);
    return operand && operand->punct_id == P::LogicalAnd && built_in(*operand);
}

bool assignment_provably_ill_formed(SymbolTable& st, const Node& e, const Scope* scope) {
    if (built_in_lvalue_operand_missing(st, e, scope)) return true;
    if (e.kind != NodeKind::BinaryOp || e.punct_id != PunctuatorId::Assign
        || e.children.size() != 2 || !e.children[0] || !e.children[1]
        || e.is_dependent || tree_has_dependent_name_ref(e)) return false;
    const NodePtr target = probed_operand_type(*e.children[0], st, scope);
    const NodePtr source = probed_operand_type(*e.children[1], st, scope);
    if (!target || !source) return false;
    const Node* given = view_deduced_type(*source, st, scope).core;
    if (given && given->kind == NodeKind::BuiltinType && given->keyword_id == KeywordId::Void) {
        return true;
    }
    // From its own class or a derived one the implicit operators decide,
    // which `assignment_provably_deleted` reads with access and cv.
    const auto class_of = [&](const Node& t) {
        const Node* named = unwrap_type_for_probe(&t);
        return named ? class_decl_for_type(*named, st, scope, st.instance_registry()) : nullptr;
    };
    const Declaration* to = class_of(*target);
    const Declaration* from = class_of(*source);
    if (to && from && !(to->ast_node && to->ast_node->kind == NodeKind::EnumDecl)
        && (to == from || is_derived_from(from, to))
        && !probe_ref_shape(*target).is_const && !probe_ref_shape(*source).is_volatile) return false;
    bool undecided = false;
    return !can_assign_type(*target, *source, st, scope, false, false, &undecided) && !undecided;
}

namespace overload_internal {
namespace {

// Does no constructor of the class `cls`, named by `type`, take `list` in `type(list)`, and does the
// list make no object to copy and, in an aggregate, no first element ([dcl.init.general]/16.6)?
bool parenthesized_list_refused(const Node& list, const Node& type, const Declaration& cls,
                                SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (!semantics::class_body_of(&cls) || !cls.introduced_scope) return false;
    bool complete = true;
    std::vector<const Declaration*> ctors = class_constructor_candidates(cls, &st, 0, &complete);
    if (!complete || std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
            return d->owning_scope != cls.introduced_scope; })) return false;
    ctors.erase(std::remove_if(ctors.begin(), ctors.end(), [&](const Declaration* c) {
        const Node* const p = c->is_template ? nullptr : param_type_at(*c, 0);
        return p && p->kind == NodeKind::ReferenceType && !p->children.empty() && p->children[0]
            && class_decl_for_type(*p->children[0], st, c->owning_scope, registry) == &cls;
    }), ctors.end());
    PickProbe probe;
    const PickResult pick = pick_best(ctors, {&list}, st, scope, nullptr, registry, &probe);
    if (probe.undecided) return false;
    if (probe.ambiguous || (!pick.concrete && !pick.template_decl && probe.viable > 1)) return true;
    if (const Declaration* winner = pick.template_decl ? pick.template_decl : pick.concrete) {
        const Node* const p = param_type_at(*winner, 0);
        if (p && !pick.template_decl
            && braced_argument_initialization_error(list, *p, st, scope, winner->owning_scope, registry)) return true;
        if (!p || pick.template_decl) return false;
        const Scope* const ps = winner->owning_scope;
        const bool takes_list = initializer_list_element(*p, st, ps, registry) != nullptr;
        // The copy of what the list makes would be a worse one.
        if ((takes_list || names_scalar_type(p, st, ps, /*enums=*/true))
            && (winner->is_deleted || winner->access == Declaration::Access::Private
                || winner->access == Declaration::Access::Protected)) return true;
        if (takes_list) return false;
        // The list makes the parameter and an object to copy, each by a user-defined conversion: neither
        // is the better one ([over.ics.rank]/3).
        const ListConversion taken = list_conversion(list, *p, st, scope, ps, registry);
        if (!taken.known || taken.rank != kRankUserConversion) return false;
        const ListConversion made = list_conversion(list, type, st, scope, scope, registry);
        return made.known && !made.error && made.rank == kRankUserConversion;
    }
    if (probe.viable != 0) return false;
    const auto refused = [&](const Node& l, bool direct, bool also_error) {
        const ListConversion made = list_conversion(l, type, st, scope, scope, registry, direct);
        return made.known && (made.error ? also_error : made.rank == kRankIncompat);
    };
    if (!semantics::is_aggregate_class(&cls)) {
        const ListConversion made = list_conversion(list, type, st, scope, scope, registry);
        if (!made.known) return false;
        const ListTaker::By by = constructor_taking_list(list, cls, st, scope).by;
        return made.error || made.rank == kRankIncompat || by == ListTaker::By::None || by == ListTaker::By::Ambiguous;
    }
    if (!refused(list, false, true)) return false;
    Node elements;
    elements.kind = NodeKind::InitList;
    elements.children.push_back(deep_copy(list));
    return refused(elements, true, semantics::own_data_members(&cls, st).size() + cls.bases.size() == 1);
}

}  // namespace

// Is `scope` in a member or perhaps a friend of `cls`, which has a constructor that is not public?
bool constructor_may_be_accessible(const Declaration& cls, SymbolTable& st, const Scope* scope) {
    const auto constructors = class_constructor_candidates(cls, &st);
    return std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* c) {
        return c && probe_inaccessible(*c) && scope && !selected_conversion_provably_inaccessible(*c, scope);
    });
}

}  // namespace overload_internal

const char* object_copy_error(const Node* type, const Scope* type_scope, const Node& e, std::optional<bool> moved, bool direct,
                              SymbolTable& st, const Scope* scope, CopyErrors& known, bool base) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (tree_has_dependent_name_ref(e) || (type && tree_has_dependent_name_ref(*type))) return nullptr;
    const Node* const declared = type ? peel_type_alias_chain(ast_helpers::peel_cv(type), st, type_scope, registry) : nullptr;
    if (declared && declared->kind == NodeKind::ReferenceType) return nullptr;
    const Declaration* made = declared ? class_decl_for_type(*ast_helpers::peel_cv(declared), st, type_scope, registry) : nullptr;
    if (type && !made) return nullptr;
    UnevaluatedOperandScope unevaluated(scope);
    bool prvalue = false;
    const NodePtr object = probed_operand_type(e, st, scope, &prvalue);
    if (!object || object->kind != NodeKind::ReferenceType || object->children.empty()) return nullptr;
    if (moved == true) object->punct_id = PunctuatorId::LogicalAnd;
    const Declaration* const from = class_decl_for_type(strip_cv_ref(*object), st, scope, registry);
    if (!made) made = from;
    if (!from || (from != made && !is_derived_from(from, made)) || (prvalue && from == made) || made->is_template
        || !made->ast_node || made->ast_node->kind != NodeKind::ClassDecl || verdict_is_closure_class(made)) return nullptr;
    std::vector<const Declaration*> constructors = class_constructor_candidates(*made, &st);
    // One that is private is no error in a member or a friend, nor one that is protected where it makes a base.
    if (std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* c) {
            return c && probe_inaccessible(*c) && (!scope || (base && c->access == Declaration::Access::Protected)
                                                   || !selected_conversion_provably_inaccessible(*c, scope)); })) return nullptr;
    drop_inherited_ctors_hidden_by_own(constructors, *made, st, 1, from);
    // (One spelling for one class: `A` in a member of `template <Q T> class A` is no `A<int>` to the ranker.)
    const Node* const target = declared && from != made ? list_type_core(declared, st, type_scope, registry)
                                                        : list_type_core(object.get(), st, scope, registry);
    if (!target) return nullptr;
    // The objects of one class are copied in many places, and one choice is right for all of them.
    std::string question = std::to_string(reinterpret_cast<std::uintptr_t>(made)) + ' '
        + std::to_string(reinterpret_cast<std::uintptr_t>(from)) + (direct ? " d" : " c") + (!moved ? '?' : *moved ? '1' : '0');
    semantics::append_structural_key(*target, question);
    semantics::append_structural_key(*object, question);
    const auto [answer, asked_first] = known.try_emplace(std::move(question), nullptr);
    if (!asked_first) return answer->second;
    const auto choose = [&](const Node& operand) {
        bool undecided = false;
        ConstructorChoice choice = choose_constructor(*target, *made, constructors, {&operand}, st, scope, /*copy_init=*/!direct, &undecided);
        if (undecided) choice.result = ConstructorChoice::Result::Unknown;
        return choice;
    };
    const auto refused = [](const ConstructorChoice& c) {
        return c.result == ConstructorChoice::Result::None || c.result == ConstructorChoice::Result::Refused;
    };
    const ConstructorChoice copy = choose(*object);
    if (!refused(copy) || (direct && copy.deleted)) return nullptr;
    if (!moved) {
        object->punct_id = PunctuatorId::LogicalAnd;
        if (!refused(choose(*object))) return nullptr;
    }
    return answer->second = copy.result == ConstructorChoice::Result::None ? "no constructor of the class copies this object"
        : copy.deleted ? "the constructor that copies the object is deleted"
                       : "the constructor that copies the object is private or ambiguous";
}

bool object_assignment_refused(const Node& e, SymbolTable& st, const Scope* scope) {
    if (e.kind != NodeKind::BinaryOp || e.punct_id != PunctuatorId::Assign || e.children.size() != 2 || !e.children[0]
        || !e.children[1] || tree_has_dependent_name_ref(e)) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    UnevaluatedOperandScope unevaluated(scope);
    bool prvalue = false;
    const NodePtr target = probed_operand_type(*e.children[0], st, scope);
    const Node* const assigned = target ? &strip_cv_ref(*target) : nullptr;
    if (!assigned || assigned->kind == NodeKind::BuiltinType || assigned->kind == NodeKind::PointerType) return false;
    const NodePtr source = probed_operand_type(*e.children[1], st, scope, &prvalue);
    const Declaration* const cls = source ? class_decl_for_type(strip_cv_ref(*target), st, scope, registry) : nullptr;
    if (!cls || cls->is_template || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || !semantics::class_body_of(cls) || verdict_is_closure_class(cls)) return false;
    // One that is private is no error in a member or a friend.
    std::vector<Declaration*> operators;
    if (const Scope* const own = class_scope_of(*cls)) class_own_member_set(own, "operator=", operators);
    if (std::any_of(operators.begin(), operators.end(), [&](const Declaration* d) {
            return d && member_provably_inaccessible(*cls, *cls, *d, &st.root())
                && (!scope || !member_provably_inaccessible(*cls, *cls, *d, scope)); })) return false;
    // (The probe does not try what a closure converts to on a parameter that is a pointer to a function.)
    const Declaration* const from = class_decl_for_type(strip_cv_ref(*source), st, scope, registry);
    if (from && verdict_is_closure_class(from)) return false;
    // `a = X()` makes a parameter `X` in place ([dcl.init.general]/16.6.1); the probe asks how it is moved there.
    if (from && prvalue && std::any_of(operators.begin(), operators.end(), [&](const Declaration* d) {
            const Node* const type = d ? param_type_at(*d, 0) : nullptr;
            const Node* const object = type ? peel_type_alias_chain(ast_helpers::peel_cv(type), st, d->owning_scope, registry) : nullptr;
            return object && object->kind != NodeKind::ReferenceType && (d->is_const_method || !named_shape(*target, st, scope).is_const)
                && (d->is_template || class_decl_for_type(*object, st, d->owning_scope, registry) == from); })) return false;
    bool undecided = false;
    return !can_assign_type(*target, *source, st, scope, false, false, &undecided) && !undecided;
}

// Declared in overload.h.
bool constructs_of_prvalues(const Node& type, const Declaration& cls, const std::vector<const Node*>& types,
                            const std::vector<bool>& prvalues, SymbolTable& st, const Scope* scope, bool copy_init) {
    bool in_place = false;   // `1` is taken for what it is there, too, and so is an object that can be moved.
    for (std::size_t i = 0; i < types.size() && !in_place; ++i) {
        if (!prvalues[i] || !class_decl_for_type(strip_cv_ref(*types[i]), st, scope, st.instance_registry())) continue;
        bool undecided = false;
        in_place = !can_construct_type(strip_cv_ref(*types[i]), {types[i]}, st, scope, false, false, false, &undecided) || undecided;
    }
    if (!in_place) return false;
    auto constructors = class_constructor_candidates(cls, &st);
    drop_inherited_ctors_hidden_by_own(constructors, cls, st, types.size(), types.size() == 1
        ? class_decl_for_type(strip_cv_ref(*types[0]), st, scope, st.instance_registry()) : nullptr);
    const ConstructorChoice made = choose_constructor(type, cls, constructors, types, st, scope,
                                                      copy_init, nullptr, &prvalues);
    if (made.result == ConstructorChoice::Result::Found && made.constructor
        && inherited_constructor_deleted(*made.constructor, cls, st, nullptr)) return false;
    return made.result == ConstructorChoice::Result::Found || made.result == ConstructorChoice::Result::Unknown;
}

// Declared in overload.h.
std::optional<bool> constructs_of_zero(const Node& type, const Declaration& cls, const Node& zero, SymbolTable& st,
                                       const Scope* scope, bool copy_init) {
    const NodePtr number = infer_operand_type(zero, st, scope, st.instance_registry());
    if (!number) return std::nullopt;
    auto constructors = class_constructor_candidates(cls, &st);
    drop_inherited_ctors_hidden_by_own(constructors, cls, st, 1, nullptr);
    bool waits = false;
    const ConstructorChoice made = choose_constructor(strip_cv_ref(type), cls, constructors, {number.get()}, st, scope, copy_init,
                                                      &waits, nullptr, &zero);
    if (waits || made.result == ConstructorChoice::Result::Unknown) return std::nullopt;
    if (made.result != ConstructorChoice::Result::Found) return false;
    const bool deleted = made.constructor && inherited_constructor_deleted(*made.constructor, cls, st, &waits);
    return waits ? std::nullopt : std::optional<bool>(!deleted);
}

namespace overload_internal {
namespace {

// The functions among which `C(args)` and `C{args}` choose the class that `C`, the name of the class template
// `primary`, stands for ([over.match.class.deduct]/1): of each constructor, of each deduction guide, the copy
// deduction candidate and, for an aggregate, the one that takes the elements. `complete`: all are there.
class DeductionCandidates {
public:
    DeductionCandidates(const Declaration& primary, std::size_t given, bool braced, SymbolTable& st)
        : primary_(primary), given_(given), braced_(braced), st_(st) {
        const Node* const heading = primary.template_decl_node && !primary.template_decl_node->children.empty()
            ? primary.template_decl_node->children[0].get() : nullptr;
        if (!heading || heading->kind != NodeKind::TemplateParamList) {
            complete = false;
            return;
        }
        heading_ = heading;
        body_ = probe_class_body_scope(primary);
        for (const Node* const guide : primary.deduction_guides) {
            if (!guide || guide->children.size() < 3 || !guide->children[0] || !guide->children[1] || !guide->children[2]) {
                complete = false;
                continue;
            }
            const Node *constraint = nullptr, *condition = nullptr;
            bool is_explicit = false;
            for (const NodePtr& c : guide->children) {
                if (c && c->kind == NodeKind::RequiresClause) constraint = c.get();
                if (c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Explicit) is_explicit = true;
                if (c && c->kind == NodeKind::ParenExpr) condition = c.get();
            }
            add({guide->children[0].get()}, *guide->children[1], deep_copy(*guide->children[2]), primary.owning_scope,
                constraint, nullptr, OfGuide, is_explicit, condition);
        }
        if (given == 1) {
            Node params;
            params.kind = NodeKind::ParamList;
            params.children.push_back(parameter(specialization()));
            add({heading_}, params, specialization(), primary.owning_scope, primary.constraint_holder,
                primary.trailing_constraint_holder, OfCopy);
        }
        if (!body_) return;   // only declared
        const auto* const named = body_->find_direct(primary.name);
        bool constructors = false;
        for (std::size_t i = 0; named && i < named->size(); ++i) {
            const Declaration* const c = (*named)[i];
            if (!c || !c->ast_node || !is_ctor_decl(*c)) continue;
            constructors = true;
            const Node* const params = function_param_list_node(*c);
            const Node* const own = c->is_template && c->template_decl_node && !c->template_decl_node->children.empty()
                ? c->template_decl_node->children[0].get() : nullptr;
            if (!params || (c->is_template && !own)) {
                complete = false;
                continue;
            }
            const Node* const constraint = c->constraint_holder ? c->constraint_holder : primary.constraint_holder;
            add(own ? std::vector<const Node*>{heading_, own} : std::vector<const Node*>{heading_}, *params,
                specialization(), body_, constraint, c->trailing_constraint_holder,
                own ? OfConstructorTemplate : OfConstructor, c->is_explicit,
                c->is_explicit ? explicit_condition(*c->ast_node, own ? *c->template_decl_node
                                                                      : *semantics::class_body_of(&primary)) : nullptr);
        }
        constructors |= add_inherited();
        if (constructors || !primary.deduction_guides.empty() || given == 0) return;
        add_elements();
    }

    std::vector<const Declaration*> functions;
    std::vector<CallCandidate> ranked;   // the same
    // `f(X, X)` for each constructor or guide that takes a list of two as `std::initializer_list<X>`
    // ([over.match.list]/1, [temp.deduct.call]/1).
    std::vector<CallCandidate> of_list;
    bool complete = true;

    // Is `type` a `C<...>`, or a class derived from one? Empty: not known.
    std::optional<bool> is_of_the_class(const Node& type, const Scope* scope) const {
        const Node& core = strip_cv_ref(type);
        if (core.kind == NodeKind::BuiltinType || core.kind == NodeKind::PointerType || core.kind == NodeKind::ArrayType
            || core.kind == NodeKind::FunctionType || core.kind == NodeKind::MemberPointerType) return false;
        const Declaration* const cls = class_decl_for_type(core, st_, scope, st_.instance_registry());
        if (!cls || (cls->is_template && cls != &primary_)) return std::nullopt;
        return comes_from(*cls);
    }

    // Is parameter `i` of `d` a `T&&` for a parameter `T` of the class template? That is no forwarding reference
    // ([temp.deduct.call]/3) and binds rvalues alone.
    bool takes_rvalues_only(const Declaration& d, std::size_t i) const {
        if (std::find(of_class_.begin(), of_class_.end(), &d) == of_class_.end()) return false;
        const auto& params = d.ast_node->children[2]->children;
        const Node* const p = params.empty() ? nullptr : params[std::min(i, params.size() - 1)].get();
        if (!p || p->kind != NodeKind::ParamDecl || (i >= params.size() && !p->is_pack) || p->children.empty()) return false;
        const Node* const type = p->children[0].get();
        const Node* const named = type && type->kind == NodeKind::ReferenceType && type->punct_id == PunctuatorId::LogicalAnd
            ? type->children[0].get() : nullptr;
        return named && named->kind == NodeKind::NameRef
            && std::any_of(heading_->children.begin(), heading_->children.end(), [&](const NodePtr& h) {
                   return h && ast_helpers::template_param_name(*h) == named->text; });
    }

private:
    enum Precedence { OfGuide = 1, OfCopy, OfConstructor, OfConstructorTemplate, OfInherited };

    bool comes_from(const Declaration& cls, int depth = 0) const {
        return &cls == &primary_ || cls.specialization_of == &primary_
            || (depth < 16 && std::any_of(cls.bases.begin(), cls.bases.end(), [&](const Declaration* b) {
                    return b && comes_from(*b, depth + 1); }));
    }

    // The `(c)` of `explicit(c)` before the constructor `declared` in `holder`.
    static const Node* explicit_condition(const Node& declared, const Node& holder) {
        for (const NodePtr& m : holder.children) {
            const Node* found = nullptr;
            for (const Node* list = m.get(); list; list = list->children.back().get()) {
                if (list == &declared) return found;
                if (list->kind != NodeKind::DeclModifierList || list->children.empty()) break;
                for (const NodePtr& c : list->children) if (c && c->kind == NodeKind::ParenExpr) found = c.get();
            }
        }
        return nullptr;
    }

    static NodePtr parameter(NodePtr type) {
        auto p = std::make_unique<Node>();
        p->kind = NodeKind::ParamDecl;
        p->children.push_back(std::move(type));
        return p;
    }

    // A class template, whose constructors are read: the scope of its body and its parameters.
    struct Home {
        const Declaration* cls;
        const Scope* body;
        const Node* heading;
    };

    NodePtr specialization() const { return specialization(Home{&primary_, body_, heading_}); }

    // `C<T, N, P...>`
    static NodePtr specialization(const Home& of) {
        auto head = std::make_unique<Node>();
        head->kind = NodeKind::NameRef;
        head->text = of.cls->name;
        head->resolved_decl = const_cast<Declaration*>(of.cls);
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        for (const NodePtr& p : of.heading->children) {
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = p ? ast_helpers::template_param_name(*p) : std::string_view{};
            name->is_dependent = true;
            if (p && p->is_pack) {
                auto pack = std::make_unique<Node>();
                pack->kind = NodeKind::PackExpansion;
                pack->children.push_back(std::move(name));
                name = std::move(pack);
            }
            args->children.push_back(std::move(name));
        }
        auto out = std::make_unique<Node>();
        out->kind = NodeKind::TemplateId;
        out->children.push_back(std::move(head));
        out->children.push_back(std::move(args));
        return out;
    }

    // In the type `t` of a parameter of a constructor: the class's own name is `C<T>`, and a member alias
    // is what it names. False for another member of the class.
    bool outside_the_class(NodePtr& t, const Home& of, int depth = 0) const {
        if (!t || depth > 16) return depth <= 16;
        if (t->kind == NodeKind::NameRef && !is_parameter(t->text)) {
            if (t->text == of.cls->name) {
                t = specialization(of);
                return true;
            }
            const auto* const members = of.body->find_direct(t->text);
            if (!members || members->empty()) return true;
            const Node* const target = peel_type_alias_chain(t.get(), st_, of.body, nullptr);
            if (!target || target == t.get() || members->front()->is_template) return false;
            t = deep_copy(*target);
            return outside_the_class(t, of, depth + 1);
        }
        const bool named = t->kind == NodeKind::TemplateId && !t->children.empty() && t->children[0]
            && t->children[0]->kind == NodeKind::NameRef;
        if (named && of.body->find_direct(t->children[0]->text) && t->children[0]->text != of.cls->name) return false;
        const bool path = t->kind == NodeKind::QualifiedName;
        for (std::size_t i = named ? 1 : 0; i < t->children.size(); ++i) {
            // (`Base<K>::value_type`: the last name is one of `Base<K>`.)
            if (!t->children[i] || (path && i > 0 && t->children[i]->kind == NodeKind::NameRef)) continue;
            if (!outside_the_class(t->children[i], of, depth + 1)) return false;
        }
        return true;
    }

    static bool has_parameter(const Node& heading, std::string_view name) {
        return std::any_of(heading.children.begin(), heading.children.end(), [&](const NodePtr& p) {
            return p && ast_helpers::template_param_name(*p) == name; });
    }

    bool is_parameter(std::string_view name) const {
        return std::any_of(headings_.begin(), headings_.end(), [&](const Node* h) { return has_parameter(*h, name); });
    }

    static bool names(const Node& tree, std::string_view name) {
        return (tree.kind == NodeKind::NameRef && tree.text == name)
            || std::any_of(tree.children.begin(), tree.children.end(), [&](const NodePtr& c) { return c && names(*c, name); });
    }

    // The functions of the constructors that `using Q::Q;` inherits ([over.match.class.deduct]/1.5): those of the
    // base class template, whose parameters are the arguments that the class gives it. Are there any?
    bool add_inherited() {
        const Node* const body = semantics::class_body_of(&primary_);
        bool any = false;
        for (std::size_t i = 0; body && i < body->children.size(); ++i) {
            const Node* const m = body->children[i].get();
            if (!m || m->kind != NodeKind::UsingDecl || m->keyword_id == KeywordId::Enum) continue;
            const Node* const path = m->children.empty() ? nullptr : m->children[0].get();
            const bool read = path && path->kind == NodeKind::QualifiedName && path->children.size() == 2 && path->children[0]
                && path->children[1];
            const Node* base = read ? path->children[0].get() : nullptr;
            if (base && base->kind == NodeKind::NameRef) base = peel_type_alias_chain(base, st_, body_, nullptr);
            const Declaration* const cls = base ? class_named(*base) : nullptr;
            if (read && !semantics::inherits_constructors(primary_, *m)
                && (path->children[1]->kind != NodeKind::NameRef || (cls && path->children[1]->text != cls->name)))
                continue;   // `using Base::insert;`
            any = true;
            if (!cls || !(cls->is_template ? add_constructors_of(*cls, *base) : gives_no_argument_to_some())) complete = false;
        }
        return any;
    }

    // Has the class a parameter without a default argument, which a constructor of a class that is no template
    // cannot name?
    bool gives_no_argument_to_some() const {
        return std::any_of(heading_->children.begin(), heading_->children.end(), [](const NodePtr& p) {
            return p && p->kind == NodeKind::TemplateTypeParam && !p->is_pack && !ast_helpers::template_param_default(*p); });
    }

    // The class or the class template that `B` or `B<T>` in the class names.
    const Declaration* class_named(const Node& type) const {
        const bool id = type.kind == NodeKind::TemplateId && type.children.size() == 2 && type.children[0] && type.children[1];
        const Node* const head = id ? type.children[0].get() : &type;
        if (id && class_template_primary(*head)) return class_template_primary(*head);
        const Declaration* found = head->resolved_decl;
        if (!found && head->kind == NodeKind::NameRef) {
            LookupRequest wanted;
            wanted.path.push_back(head->text);
            wanted.from_scope = body_;
            const LookupResult is = lookup(st_, wanted);
            if (is.candidates.size() == 1) found = is.candidates[0];
        }
        return found && found->kind == DeclKind::Type && found->ast_node && found->ast_node->kind == NodeKind::ClassDecl
            && found->is_template == id && (!id || found->template_decl_node) && !found->is_specialization ? found : nullptr;
    }

    // False where one of the constructors of `written`, a `cls<...>`, is not read.
    bool add_constructors_of(const Declaration& cls, const Node& written) {
        const Node* const heading = cls.template_decl_node && !cls.template_decl_node->children.empty()
            ? cls.template_decl_node->children[0].get() : nullptr;
        Scope* const body = probe_class_body_scope(cls);
        const auto& given = written.children[1]->children;
        if (!heading || !body || heading->children.size() != given.size() || !st_.specializations_of(&cls).empty()
            || !cls.deduction_guides.empty()) return false;
        SubstitutionMap arguments;
        for (std::size_t i = 0; i < given.size(); ++i) {
            const NodePtr& p = heading->children[i];
            if (!p || p->is_pack || !given[i] || given[i]->kind == NodeKind::PackExpansion) return false;
            arguments[ast_helpers::template_param_name(*p)] = given[i].get();
        }
        bool read = true;
        const auto* const named = body->find_direct(cls.name);
        for (std::size_t i = 0; named && i < named->size(); ++i) {
            const Declaration* const c = (*named)[i];
            if (!c || !c->ast_node || !is_ctor_decl(*c)) continue;
            const Node* const params = function_param_list_node(*c);
            const Node* const own = c->is_template && c->template_decl_node && !c->template_decl_node->children.empty()
                ? c->template_decl_node->children[0].get() : nullptr;
            if (!params || (c->is_template && !own)) {
                read = false;
                continue;
            }
            NodePtr taken = deep_copy(*params);
            headings_ = {heading};
            if (own) headings_.push_back(own);
            bool plain = true;
            for (const NodePtr& p : taken->children)
                plain = plain && p && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0]
                    && outside_the_class(p->children[0], Home{&cls, body, heading});
            SubstitutionResult made = plain ? substitute(*taken, arguments, {}, st_.target_info()) : SubstitutionResult{};
            if (!plain || !made.ok || !made.tree) {
                read = false;
                continue;
            }
            // `Q(size_t, H<T> = {})` gives no argument to `T`, and `T` has no default one: nothing is deduced.
            const auto& types = made.tree->children;
            if (std::any_of(heading_->children.begin(), heading_->children.end(), [&](const NodePtr& p) {
                    return p && p->kind == NodeKind::TemplateTypeParam && !p->is_pack && !ast_helpers::template_param_default(*p)
                        && std::none_of(types.begin(), types.begin() + std::min(types.size(), given_), [&](const NodePtr& t) {
                               return names(*t->children[0], ast_helpers::template_param_name(*p)); }); })) continue;
            const bool constrained = c->constraint_holder || c->trailing_constraint_holder || cls.constraint_holder
                || (own && std::any_of(own->children.begin(), own->children.end(), [&](const NodePtr& p) {
                        // (One that is also the name of a parameter of the class is not renamed.)
                        return !p || p->kind != NodeKind::TemplateTypeParam || has_parameter(*heading_, ast_helpers::template_param_name(*p)); }));
            if (constrained || (c->is_explicit && explicit_condition(*c->ast_node, own ? *c->template_decl_node
                                                                                       : *semantics::class_body_of(&cls)))) {
                read = false;
                continue;
            }
            add(own ? std::vector<const Node*>{heading_, own} : std::vector<const Node*>{heading_}, *made.tree, specialization(),
                primary_.owning_scope, nullptr, nullptr, OfInherited, c->is_explicit);
        }
        return read;
    }

    void add_elements() {
        const Node* const body = semantics::class_body_of(&primary_);
        // (Whether a class with a dependent base is an aggregate is not read. `Bs...` is no base in `bases`.)
        const Node* const cls = primary_.ast_node;
        const bool derived = !primary_.bases.empty()
            || (cls && std::any_of(cls->children.begin(), cls->children.end(), [](const NodePtr& c) {
                   return c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList); }));
        if (!body || !semantics::is_aggregate_class(&primary_) || derived) {
            if (body && derived) complete = false;
            return;
        }
        Node params;
        params.kind = NodeKind::ParamList;
        for (const NodePtr& m : body->children) {
            if (params.children.size() == given_) break;
            if (m && ast_helpers::is_anonymous_member(*m)) {
                complete = false;
                return;
            }
            const Node* const field = m ? ast_helpers::nonstatic_data_member(m.get()) : nullptr;
            if (!field || ast_helpers::is_unnamed_bit_field(*field)) continue;
            if (field->children.empty() || !field->children[0]) {
                complete = false;
                return;
            }
            const Node& type = *field->children[0];
            // An element that takes several items without a brace of its own ([dcl.init.aggr]/15).
            const Node& core = strip_cv_ref(type);
            if (type.kind == NodeKind::ArrayType || (braced_ && type.kind != NodeKind::ReferenceType
                    && core.kind != NodeKind::BuiltinType && core.kind != NodeKind::PointerType
                    && !tree_has_dependent_name_ref(core))) {
                complete = false;
                return;
            }
            params.children.push_back(parameter(deep_copy(type)));
        }
        if (params.children.size() < given_) return;   // too many initializers
        add({heading_}, params, specialization(), body_, primary_.constraint_holder, primary_.trailing_constraint_holder,
            OfConstructor);
    }

    // The `X` where the first of `params` is a `std::initializer_list<X>` and any other has a default argument.
    static const Node* element_of_list(const Node& params) {
        for (std::size_t i = 1; i < params.children.size(); ++i) {
            const Node* const p = params.children[i].get();
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.size() < 3) return nullptr;
        }
        const Node* const p = params.children.empty() ? nullptr : params.children[0].get();
        const Node* const type = p && p->kind == NodeKind::ParamDecl && !p->is_pack && !p->children.empty()
            ? p->children[0].get() : nullptr;
        if (!type || type->kind != NodeKind::TemplateId || type->children.size() < 2 || !type->children[0]
            || !type->children[1] || type->children[1]->children.size() != 1) return nullptr;
        const Node* head = type->children[0].get();
        if (head->kind == NodeKind::QualifiedName && !head->children.empty()) head = head->children.back().get();
        const Node* const element = type->children[1]->children[0].get();
        return head && head->kind == NodeKind::NameRef && head->text == "initializer_list" && element
            && element->kind != NodeKind::PackExpansion ? element : nullptr;
    }

    // `(std::initializer_list<X>, const C&)` and `(tag, std::initializer_list<X>)` take no whole list
    // ([dcl.init.list]/2): each `std::initializer_list` is the type of a parameter that has an argument of its own.
    static bool takes_lists_beside_others(const Node& params) {
        bool other = false;   // a parameter after the first with no default argument
        for (std::size_t i = 0; i < params.children.size(); ++i) {
            const Node* const p = params.children[i].get();
            if (!p || p->kind != NodeKind::ParamDecl || p->children.empty() || !p->children[0]) return false;
            other |= i > 0 && p->children.size() < 3;
            if (!names_a_list(*p->children[0])) continue;
            const Node& type = *p->children[0];
            const Node* head = type.kind == NodeKind::TemplateId && !type.children.empty() ? type.children[0].get() : nullptr;
            if (head && head->kind == NodeKind::QualifiedName && !head->children.empty()) head = head->children.back().get();
            if (p->is_pack || !head || head->kind != NodeKind::NameRef || head->text != "initializer_list") return false;
        }
        return other || (!params.children.empty() && !names_a_list(*params.children[0]->children[0]));
    }

    void add(std::vector<const Node*> headings, const Node& params, NodePtr result, Scope* scope, const Node* constraint,
             const Node* trailing, Precedence precedence, bool is_explicit = false, const Node* condition = nullptr,
             bool whole_list = false) {
        if (braced_ && !whole_list && names_a_list(params)) {
            if (const Node* const element = given_ ? element_of_list(params) : nullptr) {
                Node each;
                each.kind = NodeKind::ParamList;
                for (std::size_t i = 0; i < given_; ++i) each.children.push_back(parameter(deep_copy(*element)));
                add(headings, each, deep_copy(*result), scope, constraint, trailing, precedence, is_explicit, condition, true);
            } else if (given_ == 0 || !takes_lists_beside_others(params)) {
                complete = false;
            }
        }
        headings_ = std::move(headings);
        auto heading = std::make_unique<Node>();
        heading->kind = NodeKind::TemplateParamList;
        for (const Node* const h : headings_)
            for (const NodePtr& p : h->children) if (p) heading->children.push_back(deep_copy(*p));
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = primary_.name;
        auto function = std::make_unique<Node>();
        function->kind = NodeKind::FuncDecl;
        function->children.push_back(std::move(result));
        function->children.push_back(std::move(name));
        function->children.push_back(deep_copy(params));
        Node* const made = function.get();
        if (is_explicit) {
            auto modifiers = std::make_unique<Node>();
            modifiers->kind = NodeKind::DeclModifierList;
            modifiers->children.push_back(std::make_unique<Node>());
            modifiers->children[0]->kind = NodeKind::TokenKw;
            modifiers->children[0]->keyword_id = KeywordId::Explicit;
            if (condition) modifiers->children.push_back(deep_copy(*condition));
            modifiers->children.push_back(std::move(function));
            function = std::move(modifiers);
        }
        auto whole = std::make_unique<Node>();
        whole->kind = NodeKind::TemplateDecl;
        whole->children.push_back(std::move(heading));
        whole->children.push_back(std::move(function));
        auto d = std::make_unique<Declaration>();
        d->kind = DeclKind::Function;
        d->name = primary_.name;
        d->owning_scope = scope;
        d->is_static_member = scope && scope->kind == ScopeKind::Class;
        d->ast_node = made;
        d->is_template = !whole->children[0]->children.empty();
        d->is_explicit = is_explicit;
        if (is_explicit && condition && !d->is_template) {
            const ConstraintResult is = evaluate_constraint(*condition, {}, {}, st_, scope);
            if (is.undecided) complete = false;
            d->is_explicit = is.satisfied;
        }
        d->template_decl_node = d->is_template ? whole.get() : nullptr;
        d->constraint_holder = constraint;
        d->trailing_constraint_holder = trailing;
        const auto& taken = made->children[2]->children;
        const auto needed = std::count_if(taken.begin(), taken.end(), [](const NodePtr& p) {
            return p && p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() < 3; });
        const int most = param_list_has_pack(*d) || decl_has_c_ellipsis(*d) ? -1 : param_count(*d);
        if ((most >= 0 && static_cast<int>(given_) > most) || static_cast<std::ptrdiff_t>(given_) < needed) return;
        for (const NodePtr& p : taken) {
            if (!p || p->kind != NodeKind::ParamDecl || p->children.empty() || !p->children[0]) continue;
            if ((scope == body_ && !outside_the_class(p->children[0], Home{&primary_, body_, heading_})) || names_nothing_known(*p->children[0])) complete = false;
        }
        std::vector<CallCandidate>& phase = whole_list ? of_list : ranked;
        phase.push_back({d.get()});
        phase.back().guide = precedence;
        if (!whole_list) functions.push_back(d.get());
        if (std::find(headings_.begin(), headings_.end(), heading_) != headings_.end()) of_class_.push_back(d.get());
        owned_.push_back(std::move(d));
        trees_.push_back(std::move(whole));
    }

    // A constrained guide that is not parsed leaves the names of its parameters behind.
    bool names_nothing_known(const Node& n) const {
        if (n.kind == NodeKind::NameRef && !n.text.empty() && !n.resolved_decl && !n.is_dependent && !is_parameter(n.text))
            return true;
        return n.kind != NodeKind::QualifiedName && std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && names_nothing_known(*c); });
    }

    // `std::initializer_list<T>`, which takes the whole list ([over.match.list]/1).
    static bool names_a_list(const Node& n) {
        return (n.kind == NodeKind::NameRef && n.text == "initializer_list")
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_a_list(*c); });
    }

    const Declaration& primary_;
    std::size_t given_;
    bool braced_;
    SymbolTable& st_;
    const Node* heading_ = nullptr;
    Scope* body_ = nullptr;
    std::vector<const Node*> headings_;   // of the function that is being made
    std::vector<const Declaration*> of_class_;   // the functions with the parameters of the class template
    std::vector<NodePtr> trees_;
    std::vector<std::unique_ptr<Declaration>> owned_;   // after the trees they name, to be gone before them (NodeLink)
};

// Is the guide `d`, declared `explicit`, explicit for the arguments `values`? Empty: its condition has no value.
std::optional<bool> guide_is_explicit(const Declaration& d, const std::vector<const Node*>& values, SymbolTable& st,
                                      const Scope* scope) {
    if (!d.template_decl_node) return true;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool undecided = false;
    rank_template_candidate(d, values, st, scope, nullptr, mapping, packs, storage, nullptr, nullptr, &undecided);
    const bool is = template_specialization_is_explicit(*d.template_decl_node, d.is_explicit, mapping, packs, st,
                                                        d.owning_scope, &undecided);
    return undecided ? std::nullopt : std::optional<bool>(is);
}

// The choice among the guides of a class template for the initializer `args`. Empty `left`: none of them takes it.
struct GuideChoice {
    bool known = false;   // `left` holds each guide that may be the one
    bool tie = false;     // two of `left` are equally good, and none is better
    bool best = false;    // the one in `left` is chosen
    std::vector<const Declaration*> left;
    std::vector<const Node*> values;   // the arguments
};

// `converting`: of `C c = e;`, where no explicit guide is a candidate ([over.match.copy]/1).
GuideChoice choose_guide(const DeductionCandidates& all, GuideChoice given, const std::vector<NodePtr>& types, bool converting,
                         SymbolTable& st, const Scope* scope) {
    const std::vector<const Node*>& values = given.values;
    const auto refuses_lvalue = [&](const Declaration& d) {
        for (std::size_t i = 0; i < values.size(); ++i)
            if (all.takes_rvalues_only(d, i) && arg_category(*values[i], types[i].get(), st, scope) == refbind::Category::LValue
                && strip_cv_ref(*types[i]).kind != NodeKind::FunctionType) return true;
        return false;
    };
    const auto refused = [&](const Declaration& d) {
        return refuses_lvalue(d) || deduction_provably_fails(st, d, values, types, scope)
            || candidate_refused_by_proof(st, &d, values, types, {&d}, scope)
            || (d.is_template && no_deduction_takes(d, values, types, st, scope, /*members=*/false));
    };
    // Those that take the whole list come first ([over.match.list]/1), but `C{c}` of a `C<int>` copies.
    const std::optional<bool> copied = all.of_list.empty() || values.size() != 1 ? false : all.is_of_the_class(*types[0], scope);
    if (!copied) return given;
    std::vector<CallCandidate> candidates;
    for (const CallCandidate& c : all.of_list) {
        if (*copied || refused(*c.decl)) continue;
        candidates.push_back(c);
        given.left.push_back(c.decl);
    }
    if (!candidates.empty()) {
        // (Two that convert are compared as lists, by the worst of the elements: a tie is not read here.)
        RankedCandidates ranked;
        if (candidates.size() > 1 && all.complete
            && !candidates_tie(st, candidates, nullptr, values, types, scope, [](const CallCandidate&) { return false; },
                               nullptr, {}, &ranked) && !ranked.none && ranked.best != SIZE_MAX)
            given.left = {ranked.viable[ranked.best].decl};
        given.known = given.best = all.complete && given.left.size() == 1;
        return given;
    }
    bool undecided = false;
    for (const CallCandidate& c : all.ranked) {
        const Declaration& d = *c.decl;
        if (refused(d)) continue;
        if (converting && d.is_explicit) {
            const std::optional<bool> is = guide_is_explicit(d, values, st, scope);
            undecided |= !is;
            if (is != false) continue;
        }
        candidates.push_back(c);
        given.left.push_back(&d);
    }
    if (!all.complete || undecided) return given;
    given.known = true;
    if (given.left.empty()) return given;
    RankedCandidates ranked;
    given.tie = candidates_tie(st, candidates, nullptr, values, types, scope, [](const CallCandidate&) { return false; },
                               nullptr, {}, &ranked);
    if (ranked.none) given.left.clear();
    const Declaration* best = ranked.best != SIZE_MAX ? ranked.viable[ranked.best].decl : nullptr;
    if (!given.tie && !ranked.none && !best
        && ranker_models_the_call(given.left, values, types, st, scope, [](const Declaration*) { return false; })) {
        PickProbe probe;
        const PickResult pick = pick_best(given.left, values, st, scope, nullptr, nullptr, &probe);
        if (!probe.undecided && !probe.ambiguous) best = pick.template_decl ? pick.template_decl : pick.concrete;
    }
    given.best = best;
    if (best) given.left = {best};
    return given;
}

// The values and the types of the initializer, false where one has no type.
bool read_initializer(const Node& args, GuideChoice& given, std::vector<NodePtr>& types, SymbolTable& st, const Scope* scope) {
    for (const NodePtr& a : args.children) {
        if (!a || a->is_pack || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList
            || a->kind == NodeKind::DesignatedInit) return false;
        NodePtr type = infer_operand_type(*a, st, scope, nullptr);
        if (!type || tree_has_dependent_name_ref(*type) || semantics::is_undeduced_class(*type, scope)) return false;
        given.values.push_back(a.get());
        types.push_back(std::move(type));
    }
    return true;
}

// The class that the guide `d` gives, or null.
NodePtr class_of_guide(const Declaration& d, const std::vector<const Node*>& values, SymbolTable& st, const Scope* scope) {
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool undecided = false, constraint_undecided = false;
    if (d.is_template
        && (rank_template_candidate(d, values, st, scope, nullptr, mapping, packs, storage, nullptr, nullptr, &undecided,
                                    nullptr, &constraint_undecided) == kRankIncompat || undecided || constraint_undecided))
        return nullptr;
    SubstitutionResult made = substitute(*d.ast_node->children[0], mapping, packs, st.target_info());
    if (!made.ok || !made.tree || tree_has_dependent_name_ref(*made.tree)) return nullptr;
    const long guesses = undecided_alias_pick_count();
    reduce_inferred_alias_ids(made.tree, st);
    if (undecided_alias_pick_count() != guesses) return nullptr;   // the guess of a type is no class
    return std::move(made.tree);
}

// Has `C(args)` or `C{args}`, where `C` names a class template, provably no class: none can be deduced, or the
// one that is deduced is not made from `args` ([dcl.type.class.deduct]/2)?
bool class_deduction_provably_fails(SymbolTable& st, const Node& call, const Scope* scope) {
    const Node& args = *call.children[1];
    const bool braced = args.kind == NodeKind::InitList;
    const Declaration* const primary = class_template_primary(*call.children[0]);
    GuideChoice given;
    std::vector<NodePtr> types;
    if (!primary || !scope || !read_initializer(args, given, types, st, scope)) return false;
    bool waits = false;
    for (const NodePtr& type : types) waits |= request_associated_classes(*type, st, scope);
    if (waits) {
        note_class_request_waited_for();
        return false;
    }
    const DeductionCandidates all(*primary, given.values.size(), braced, st);
    const GuideChoice choice = choose_guide(all, std::move(given), types, /*converting=*/false, st, scope);
    if (!choice.known) return false;
    if (choice.tie) return true;
    // Whichever of them is chosen, its class is not made from the arguments.
    return std::all_of(choice.left.begin(), choice.left.end(), [&](const Declaration* d) {
        NodePtr made = class_of_guide(*d, choice.values, st, scope);
        // (`Q(T)` of a `Q<int()>` takes a pointer, which is not read.)
        if (!made || (made->kind == NodeKind::TemplateId && !made->children.empty()
                      && std::any_of(made->children.back()->children.begin(), made->children.back()->children.end(),
                                     [](const NodePtr& a) { return a && a->kind == NodeKind::FunctionType; }))) return false;
        if (request_associated_classes(*made, st, scope)) {
            note_class_request_waited_for();
            return false;
        }
        Node construction;
        construction.kind = NodeKind::CallExpr;
        construction.children.push_back(std::move(made));
        construction.children.push_back(deep_copy(args));
        return construction_provably_ill_formed(st, construction, scope)
            || (braced && call_braced_initialization_error(st, construction, const_cast<Scope*>(scope)));
    });
}

}  // namespace
}  // namespace overload_internal

// See overload.h.
DeducedClass deduce_class(SymbolTable& st, const Declaration& primary, const Node& args, bool braced, ClassInit init,
                          const Scope* scope) {
    DeducedClass out;
    GuideChoice given;
    std::vector<NodePtr> types;
    UnevaluatedOperandScope unevaluated(scope);
    if (!scope || args.children.empty() || !read_initializer(args, given, types, st, scope)) return out;
    const DeductionCandidates all(primary, given.values.size(), braced, st);
    const long waited = class_requests_waited_for();
    const GuideChoice choice = choose_guide(all, std::move(given), types, init == ClassInit::Copy && !braced, st, scope);
    // `C c(a)` with `const A<int>& a`: that `A<int>` is no `C` is known when it is made.
    if (!choice.best && choice.left.size() > 1)
        for (const NodePtr& type : types)
            if (request_associated_classes(*type, st, scope)) note_class_request_waited_for();
    out.waits = !choice.best && waited != class_requests_waited_for();
    if (!choice.known) return out;
    if (choice.tie || choice.left.empty()) {
        // An argument's class that is not made yet may convert.
        out.known = std::none_of(types.begin(), types.end(), [&](const NodePtr& t) {
            return request_associated_classes(*t, st, scope); });
        out.ambiguous = choice.tie;
        return out;
    }
    if (!choice.best) return out;
    const Declaration& best = *choice.left[0];
    if (init == ClassInit::Copy && best.is_explicit) {   // `C c = {e};` ([over.match.list]/1)
        const std::optional<bool> is = guide_is_explicit(best, choice.values, st, scope);
        out.known = is == true;
        if (is != false) return out;
    }
    out.type = class_of_guide(best, choice.values, st, scope);
    out.known = out.type != nullptr;
    return out;
}

// `V(0)`, where no constructor takes the zero: the first element of an aggregate `V` is copied from it
// ([dcl.init.general]/16.6.2.2). A pointer is, too.
static bool first_element_refuses_zero(const Declaration& cls, const Node& zero, SymbolTable& st, const Scope* scope) {
    const auto refuses = [&](const Node& type, const Declaration* made) {
        return made && made->ast_node && (made->ast_node->kind == NodeKind::EnumDecl
            || constructs_of_zero(type, *made, zero, st, scope, /*copy_init=*/true) == false);
    };
    if (!cls.bases.empty()) {
        Node name;
        name.kind = NodeKind::NameRef;
        name.text = cls.bases[0] ? cls.bases[0]->name : std::string_view();
        name.resolved_decl = cls.bases[0];
        return refuses(name, cls.bases[0]);
    }
    const auto members = semantics::own_data_members(&cls, st);
    const Node* const written = members.empty() ? nullptr : ast_helpers::child_at(*members[0]->ast_node, 0);
    if (members.empty()) return true;
    const Node* const type = written ? ast_helpers::peel_cv(peel_type_alias_chain(ast_helpers::peel_cv(written), st,
                                                                                  members[0]->owning_scope, st.instance_registry())) : nullptr;
    if (!type || type->kind == NodeKind::ReferenceType) return false;
    return type->kind == NodeKind::ArrayType
        || refuses(*type, class_decl_for_type(*type, st, members[0]->owning_scope, st.instance_registry()));
}

bool construction_provably_ill_formed(SymbolTable& st, const Node& call, const Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2 || !call.children[0]
        || !call.children[1]
        || (call.children[1]->kind != NodeKind::ArgList
            && call.children[1]->kind != NodeKind::InitList)
        || call.is_dependent || tree_has_dependent_name_ref(call)) return false;
    const Node& type = *call.children[0];
    if ((type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedName) && semantics::is_undeduced_class(type, scope))
        return class_deduction_provably_fails(st, call, scope);
    if (call.children[1]->children.empty() && call.children[1]->kind == NodeKind::ArgList) return false;
    const Node& args = *call.children[1];
    const bool braced = args.kind == NodeKind::InitList;
    const InstanceRegistry* registry = st.instance_registry();
    const Node* t = ast_helpers::peel_cv(&type);
    if (t && (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName)) {
        const Declaration* named = t->resolved_decl;
        if (!named || (named->kind != DeclKind::Type && named->kind != DeclKind::TypeAlias)
            || named->is_template) return false;
        t = ast_helpers::peel_cv(peel_type_alias_chain(t, st, scope, registry));
    }
    if (!t) return false;
    const bool of_list = !braced && args.children.size() == 1 && args.children[0]
        && args.children[0]->kind == NodeKind::InitList;   // `T({…})`
    // `C&(x)` is the cast `(C&)x`, which operands_provably_refused judges.
    if (!braced && t->kind == NodeKind::ReferenceType) return of_list;
    // `int&{1, 2}`, `C&{1, 2}`: a list of two makes no such object, or one that the reference does not bind ([dcl.init.list]/3).
    if (t->kind == NodeKind::ReferenceType && args.children.size() > 1
        && std::none_of(args.children.begin(), args.children.end(), [](const NodePtr& a) {
               return !a || a->is_pack || a->kind == NodeKind::PackExpansion; })) {
        const Node* const object = peel_type_alias_chain(ast_helpers::child_at(*t, 0), st, scope, registry);
        const Node* const core = object ? peel_type_alias_chain(&strip_cv_ref(*object), st, scope, registry) : nullptr;
        if (core && (core->kind == NodeKind::BuiltinType || core->kind == NodeKind::PointerType || core->kind == NodeKind::MemberPointerType
                     || (t->punct_id == PunctuatorId::Amp && !value_category::is_const_qualified_type(object)
                         && !value_category::is_const_qualified_type(core))))
            return true;
    }
    bool scalar = t->kind == NodeKind::PointerType || t->kind == NodeKind::MemberPointerType
        || (t->kind == NodeKind::BuiltinType && t->keyword_id != KeywordId::Void
            && t->keyword_id != KeywordId::Auto);
    const Declaration* cls = scalar ? nullptr : class_decl_for_type(*t, st, scope, registry);
    scalar = scalar || (cls && cls->ast_node && cls->ast_node->kind == NodeKind::EnumDecl);
    if (scalar) {
        if (args.children.empty()) return false;
        // One value at most, and no list ([expr.type.conv]/2, [dcl.init.list]/3.9).
        for (const auto& a : args.children)
            if (!a || a->is_pack || a->kind == NodeKind::PackExpansion) return false;
        if (args.children.size() > 1 || args.children[0]->kind == NodeKind::InitList) return true;
        // `E{1}` may name a value of the enumeration ([dcl.init.list]/3.8).
        if (cls && braced) return false;
    } else if (braced && t->kind == NodeKind::ArrayType) {
        UnevaluatedOperandScope unevaluated(scope);
        const ListConversion made = list_conversion(args, *t, st, scope, scope, registry, /*direct=*/true);
        return made.known && (made.error || made.rank == kRankIncompat);
    } else if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->ast_node
               || cls->ast_node->kind != NodeKind::ClassDecl) {
        return false;
    } else if (constructor_may_be_accessible(*cls, st, scope)) {
        return false;
    } else if (braced && initializer_list_element(*t, st, scope, registry)) {
        // It has the array of its elements ([dcl.init.list]/6), or is a copy of another one.
        UnevaluatedOperandScope unevaluated(scope);
        const ListConversion made = list_conversion(args, type, st, scope, scope, registry, /*direct=*/true);
        if (!made.known || made.error || made.rank != kRankIncompat) return false;
        if (args.children.size() > 1) return true;
    } else if (braced && semantics::is_aggregate_class(cls)) {
        UnevaluatedOperandScope unevaluated(scope);
        const ListConversion made = list_conversion(args, type, st, scope, scope, registry, /*direct=*/true);
        return made.known && !made.error && made.rank == kRankIncompat;
    } else if (args.children.empty()) {
        return false;
    } else if (of_list) {
        UnevaluatedOperandScope unevaluated(scope);
        return parenthesized_list_refused(*args.children[0], type, *cls, st, scope);
    } else if (braced) {
        if (std::any_of(args.children.begin(), args.children.end(),
                        [](const NodePtr& a) { return a && a->kind == NodeKind::InitList; })) {
            UnevaluatedOperandScope unevaluated(scope);
            const ListConversion made = list_conversion(args, type, st, scope, scope, registry, /*direct=*/true);
            return made.known && !made.error && made.rank == kRankIncompat;
        }
        if (class_may_take_a_list(*cls, st)) {
            UnevaluatedOperandScope unevaluated(scope);
            const ListConversion made = list_conversion(args, type, st, scope, scope, registry, /*direct=*/true);
            return made.known && (made.error || made.rank == kRankIncompat);
        }
    }
    if (cls && !scalar && args.children.size() == 1 && args.children[0] && ast_helpers::is_zero_literal(*args.children[0]))
        if (const auto made = constructs_of_zero(*t, *cls, *args.children[0], st, scope, /*copy_init=*/false))
            return !*made && (braced || !semantics::is_aggregate_class(cls) || first_element_refuses_zero(*cls, *args.children[0], st, scope));
    std::vector<NodePtr> owned;
    std::vector<const Node*> types;
    std::vector<bool> prvalues;
    bool prvalue = false;
    for (const auto& a : args.children) {
        NodePtr at = a ? probed_operand_type(*a, st, scope, &prvalue) : nullptr;
        if (!at) return false;
        types.push_back(at.get());
        prvalues.push_back(prvalue);
        owned.push_back(std::move(at));
    }
    // A literal initializes an element that is an array of characters ([dcl.init.string]), which its type does not say.
    if (!scalar && !braced && semantics::is_aggregate_class(cls)
        && std::any_of(args.children.begin(), args.children.end(), [](const NodePtr& a) {
               return ast_helpers::peel_parens(a.get())->kind == NodeKind::StringLit; })) {
        const auto members = semantics::own_data_members(cls, st);
        if (!cls->bases.empty() || std::any_of(members.begin(), members.end(), [&](const Declaration* m) {
                const Node* const of = ast_helpers::child_at(*m->ast_node, 0);
                const Node* const core = of ? list_type_core(of, st, m->owning_scope, registry) : nullptr;
                return !core || core->kind == NodeKind::ArrayType; })) return false;
    }
    // `X(X())` is the object that `X()` makes ([dcl.init.general]/16.6.1).
    if (!scalar && prvalue && types.size() == 1
        && class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry) == cls) return false;
    // `bool{nullptr}` is direct-initialisation too ([conv.bool]).
    if (scalar && t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Bool
        && class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry) == nullptr) return false;
    if (scalar && !braced) {
        // `int(x)` is the cast `(int)x` ([expr.type.conv]/2), which can do
        // more than initialise — except from a class.
        const Declaration* from = class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry);
        if (!from || !from->ast_node || (from->ast_node->kind != NodeKind::ClassDecl && !verdict_is_closure_class(from))) return false;
    }
    // The pointer that a closure converts to narrows in braces ([dcl.init.list]/7.5).
    if (scalar && braced && t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Bool
        && verdict_is_closure_class(class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry))) return true;
    bool undecided = false;
    if (can_construct_type(*t, types, st, scope, false, false, false, &undecided) || undecided) return false;
    // `const X&{a}` is bound to the object `X{a}` ([dcl.init.list]/3.10), where `a` is no `X` itself.
    if (braced && cls && t->kind == NodeKind::ReferenceType
        && (t->punct_id == PunctuatorId::LogicalAnd || value_category::is_const_qualified_type(t->children[0].get()))) {
        const Declaration* const from = class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry);
        if ((!from || (from != cls && !is_derived_from(from, cls)))
            && (can_construct_type(*t->children[0], types, st, scope, false, false, false, &undecided) || undecided))
            return false;
    }
    if (const Declaration* const from = scalar
            ? class_decl_for_type(*unwrap_type_for_probe(types[0]), st, scope, registry) : nullptr;
        from && !verdict_is_closure_class(from) && !context_is_unprivileged(*from, scope) && !class_has_no_conversion_function(*from, 0, &st, registry))
        return false;   // a member or a friend may use what is private
    return scalar || !constructs_of_prvalues(*t, *cls, types, prvalues, st, scope);
}

const Declaration* pick_ctor_template(
        const std::vector<const Declaration*>& candidates,
        const std::vector<const Node*>& args,
        SymbolTable& st,
        const Scope* scope,
        const InstanceRegistry* registry) {
    for (const Declaration* d : candidates) {
        if (!d || !d->is_template || !d->ast_node
            || (d->ast_node->kind != NodeKind::CtorDef
                && d->ast_node->kind != NodeKind::CtorDecl)) {
            return nullptr;
        }
    }
    PickResult pick = pick_best(candidates, args, st, scope,
                                /*explicit_template_args=*/nullptr, registry);
    return pick.template_decl;
}

bool ctor_template_member_type_refuses(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                                       const Scope* scope, const InstanceRegistry* registry) {
    const auto member_type = [](const Node* t) {
        t = t ? ast_helpers::peel_cv(t) : nullptr;
        if (!t || !tree_has_dependent_name_ref(*t)) return false;
        if (t->kind == NodeKind::QualifiedName) return true;
        const Node* const head = t->kind == NodeKind::TemplateId && !t->children.empty() ? t->children[0].get() : nullptr;
        return head && head->resolved_decl && head->resolved_decl->ast_node
            && head->resolved_decl->ast_node->kind == NodeKind::UsingAliasDecl;
    };
    bool asked = false;
    for (std::size_t i = 0; i < args.size() && !asked; ++i) asked = member_type(ctor_param_type_at(d, i));
    if (!asked || std::any_of(args.begin(), args.end(), [&](const Node* a) {
            return !a || a->kind == NodeKind::InitList || !infer_type(*a, st, scope, registry); })) return false;
    PickProbe probe;
    (void)pick_best({&d}, args, st, scope, /*explicit_template_args=*/nullptr, registry, &probe);
    return probe.arity_matches != 0 && probe.viable == 0 && !probe.undecided && !probe.constraint_undecided;
}

namespace overload_internal {

PickResult best_constructor(
        const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry, bool allow_explicit) {
    auto constructors = class_constructor_candidates(cls, &st);
    const NodePtr sole = args.size() == 1 && args[0] && args[0]->kind != NodeKind::InitList
        ? infer_operand_type(*args[0], st, scope, registry) : nullptr;
    drop_inherited_ctors_hidden_by_own(constructors, cls, st, args.size(), sole
        ? class_decl_for_type(strip_cv_ref(*sole), st, scope, registry) : nullptr);
    if (!allow_explicit && drop_explicit_constructors(constructors, cls, args, st, scope, registry)) return {};
    PickProbe probe;
    PickResult pick = pick_best(constructors, args, st, scope,
                                /*explicit_template_args=*/nullptr, registry, &probe);
    if (probe.undecided || probe.ambiguous) return {};
    return pick;
}

}  // namespace overload_internal

const Declaration* constructor_with_objects(const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
                                            const Scope* scope) {
    if (cls.is_template || verdict_is_closure_class(&cls)
        || std::any_of(args.begin(), args.end(), [](const Node* a) { return !a || tree_has_dependent_name_ref(*a); })) return nullptr;
    const auto constructors = class_constructor_candidates(cls, &st);
    const auto takes_an_object = [&](const Declaration* c) {
        for (std::size_t i = 0; c && !c->is_template && i < args.size(); ++i) {
            const Node* const type = ctor_param_type_at(*c, i);
            const Node* const bare = type ? ast_helpers::peel_cv(type) : nullptr;
            if (bare && (bare->kind == NodeKind::NameRef || bare->kind == NodeKind::QualifiedName || bare->kind == NodeKind::TemplateId)
                && class_decl_for_type(*bare, st, c->owning_scope, st.instance_registry())) return true;
        }
        return false;
    };
    if (std::none_of(constructors.begin(), constructors.end(), takes_an_object)) return nullptr;
    UnevaluatedOperandScope unevaluated(scope);
    // `X(X())` is the object that `X()` makes ([dcl.init.general]/16.6.1); no constructor is called with it.
    bool prvalue = false;
    const NodePtr only = args.size() == 1 ? probed_operand_type(*args[0], st, scope, &prvalue) : nullptr;
    if (only && prvalue && class_decl_for_type(strip_cv_ref(*only), st, scope, st.instance_registry()) == &cls) return nullptr;
    return best_constructor(cls, args, st, scope, st.instance_registry()).concrete;
}

bool constructor_call_is_ambiguous(const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope,
                                   bool allow_explicit, std::unordered_map<std::string, bool>& known) {
    if (cls.kind != DeclKind::Type || cls.is_template || cls.template_decl_node || !cls.ast_node
        || cls.ast_node->kind != NodeKind::ClassDecl || verdict_is_closure_class(&cls)
        || std::any_of(args.begin(), args.end(), [](const Node* a) {
               return !a || a->kind == NodeKind::InitList || a->kind == NodeKind::PackExpansion || tree_has_dependent_name_ref(*a); })) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    auto constructors = class_constructor_candidates(cls, &st);
    const int count = static_cast<int>(args.size());
    if (std::count_if(constructors.begin(), constructors.end(), [&](const Declaration* c) {
            return c && (c->is_template || (count >= param_count_min(*c) && (count <= param_count(*c) || decl_has_c_ellipsis(*c))));
        }) < 2) return false;
    UnevaluatedOperandScope unevaluated(scope);
    // The same arguments are given to one class in many places; `0` is one of its own ([conv.ptr]/1).
    std::string question = std::to_string(reinterpret_cast<std::uintptr_t>(&cls)) + (allow_explicit ? " d" : " c");
    NodePtr first;
    for (const Node* const a : args) {
        NodePtr type = infer_operand_type(*a, st, scope, registry);
        if (!type || bit_field_named_by(*a, st, scope, registry)) return false;   // its promotion depends on its width ([conv.prom]/5)
        // What it converts to may go to the copy constructor, too, or make the object itself ([over.best.ics]/4).
        const Declaration* const from = class_decl_for_type(strip_cv_ref(*type), st, scope, registry);
        if (from && !class_provably_has_no_conversion_function(*from, st)) return false;
        // The constructors that are only implied, `X(X&&)`, take part and are no candidates here: they are the best for an `X`.
        if (from && args.size() == 1 && (from == &cls || derives_from(from, &cls, st))) return false;
        const Node* const written = ast_helpers::peel_parens(a);
        question += written->kind == NodeKind::IntegerLit ? (written->int_value == 0 ? " l0" : " l")
            : ' ' + std::to_string(static_cast<int>(argument_value_category(*a, type.get(), st, scope)));
        semantics::append_structural_key(*type, question);
        if (!first) first = std::move(type);
    }
    const auto [answer, asked_first] = known.try_emplace(std::move(question), false);
    if (!asked_first) return answer->second;
    drop_inherited_ctors_hidden_by_own(constructors, cls, st, args.size(), args.size() == 1
        ? class_decl_for_type(strip_cv_ref(*first), st, scope, registry) : nullptr);
    if (!allow_explicit && drop_explicit_constructors(constructors, cls, args, st, scope, registry)) return false;
    PickProbe probe;
    (void)pick_best(constructors, args, st, scope, /*explicit_template_args=*/nullptr, registry, &probe);
    return answer->second = probe.ambiguous && !probe.undecided && !probe.constraint_undecided;
}

const Declaration* best_constructor_if_template(
        const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry, bool allow_explicit) {
    return best_constructor(cls, args, st, scope, registry, allow_explicit).template_decl;
}

// See overload.h.
std::optional<ConvertingConstructor> converting_constructor_for(const Node& arg, const Declaration& cls,
                                                               SymbolTable& st, const Scope* scope,
                                                               bool allow_explicit) {
    const InstanceRegistry* const registry = st.instance_registry();
    const PickResult pick = best_constructor(cls, {&arg}, st, scope, registry, allow_explicit);
    if (!pick.template_decl && !pick.concrete) return std::nullopt;
    NodePtr signature;
    const Node* const param = chosen_param_type(pick, 0, st, signature);
    if (const Declaration* const by = pick.template_decl ? pick.template_decl : pick.concrete;
        !param && decl_has_c_ellipsis(*by)) {
        ConvertingConstructor out;   // `T(...)`: every other conversion is better ([over.ics.rank]/2.1)
        out.converts = true;
        out.chosen = by;
        return out;
    }
    const NodePtr from = infer_operand_type(arg, st, scope, registry);
    if (!param || !from) return std::nullopt;
    NodePtr type = deep_copy(*param);
    reduce_inferred_alias_ids(type, st);
    const int rank = !type ? kRankIncompat
        : argument_standard_rank(*from, *type, arg_category(arg, from.get(), st, scope), st, scope,
                                 cls.introduced_scope);
    if (rank == kRankIncompat) return std::nullopt;
    ConvertingConstructor out;
    out.is_template = pick.template_decl != nullptr;
    out.converts = rank >= kRankConversion;
    out.reference = type->kind == NodeKind::ReferenceType && !type->children.empty();
    out.to_const = out.reference && (top_cv_quals(*type->children[0]) & kCvConst) != 0;
    out.to_rvalue = out.reference && type->punct_id == PunctuatorId::LogicalAnd;
    out.chosen = pick.template_decl ? pick.template_decl : pick.concrete;
    return out;
}

int compare_object_bindings(const ObjectBinding& a, const ObjectBinding& b, bool rvalue) {
    using Ref = ObjectBinding::Ref;
    const int order = rvalue && a.ref != Ref::None && b.ref != Ref::None
        ? int(a.ref == Ref::Rvalue) - int(b.ref == Ref::Rvalue) : 0;
    return order != 0 ? order : int(b.adds_const) - int(a.adds_const);
}

CopyRoute constructor_against_function(const ConvertingConstructor& ctor, const ObjectBinding& function,
                                       bool const_operand, bool rvalue, bool direct) {
    if (ctor.converts) return CopyRoute::Function;
    if (ctor.reference) {
        const ObjectBinding by_ctor{ctor.to_const && !const_operand,
                                    ctor.to_rvalue ? ObjectBinding::Ref::Rvalue : ObjectBinding::Ref::Lvalue,
                                    ctor.is_template};
        if (const int order = compare_object_bindings(by_ctor, function, rvalue))
            return order > 0 ? CopyRoute::Constructor : CopyRoute::Function;
    }
    if (direct || (function.is_template && !ctor.is_template)) return CopyRoute::Constructor;
    return ctor.is_template && !function.is_template ? CopyRoute::Function : CopyRoute::Tie;
}

// See overload.h.
bool MovingTemplate::unusable_from(const Scope* from) const {
    if (ambiguous) return true;
    const Declaration* const cls = function->owning_scope ? function->owning_scope->owning_decl : nullptr;
    return decl_is_deleted(function) || (cls && member_provably_inaccessible(*cls, *cls, *function, from));
}

std::optional<MovingTemplate> template_taking_own_xvalue(const Declaration& cls, bool assign,
                                                         bool is_const, SymbolTable& st, bool* none) {
    const Scope* const body = class_scope_of(cls);
    if (!body || cls.is_template || cls.template_decl_node || !cls.ast_node) return std::nullopt;
    std::vector<const Declaration*> all;
    if (assign) {
        const auto found = body->by_name.find("operator=");
        if (found != body->by_name.end()) all = member_call_candidates(found->second, /*is_dtor_call=*/false);
    } else {
        all = class_constructor_candidates(cls, &st);
    }
    // The type of the first parameter as it is written.
    const auto first_parameter = [](const Declaration* d) -> const Node* {
        for (const auto& list : d->ast_node->children) {
            if (!list || list->kind != NodeKind::ParamList || list->children.empty()) continue;
            const Node& p = *list->children[0];
            return p.kind == NodeKind::ParamDecl && !p.children.empty() ? p.children[0].get() : nullptr;
        }
        return nullptr;
    };
    const auto by_rvalue_reference = [](const Node* type) {
        return type && type->kind == NodeKind::ReferenceType && type->punct_id == PunctuatorId::LogicalAnd;
    };
    std::vector<const Declaration*> templates;
    for (const Declaration* d : all) {
        if (!d->is_template || !d->ast_node) continue;
        // An inherited constructor takes no object of the class ([over.match.funcs.general]/9).
        if (d->owning_scope != body && !assign) continue;
        // `M(U)` gives no `M(M)` ([class.copy.ctor]/5).
        if (const Node* const p = assign ? nullptr : first_parameter(d);
            p && p->kind != NodeKind::ReferenceType && strip_cv_ref(*p).kind == NodeKind::NameRef) continue;
        const Node& fn = *d->ast_node;
        if (assign && fn.punct_id == PunctuatorId::LogicalAnd) continue;   // the subobject is an lvalue
        // A second difference: in the binding of the object, or in the class it is of.
        if (assign && (d->owning_scope != body || fn.keyword_id == KeywordId::Const
                       || fn.is_volatile_method)) return std::nullopt;
        templates.push_back(d);
    }
    if (templates.empty()) {
        if (none) *none = true;
        return std::nullopt;
    }
    const NodePtr type = add_cv_wrappers(named_class(cls, *cls.ast_node), is_const ? kCvConst : 0u);
    const NodePtr arg = declval_expression(*type);
    PickProbe probe;
    PickResult pick = pick_best(templates, {arg.get()}, st, body, /*explicit_template_args=*/nullptr,
                                st.instance_registry(), &probe);
    if (probe.ambiguous) {
        // Two templates `M(U&&)` tie: the move is deleted ([class.copy.ctor]/10).
        std::vector<const Declaration*> of_rvalue;
        for (const Declaration* d : templates)
            if (by_rvalue_reference(first_parameter(d))) of_rvalue.push_back(d);
        PickProbe among_these;
        if (!of_rvalue.empty())
            pick_best(of_rvalue, {arg.get()}, st, body, nullptr, st.instance_registry(), &among_these);
        if (!among_these.ambiguous) return std::nullopt;
        MovingTemplate tied;
        tied.function = of_rvalue.front();
        tied.ambiguous = tied.by_rvalue_reference = true;
        tied.parameter_cv = is_const ? 1u : 0u;
        return tied;
    }
    if (none && !probe.undecided && probe.viable == 0 && probe.constraint_undecided == 0) *none = true;
    if (probe.undecided || !pick.template_decl) return std::nullopt;
    NodePtr signature;
    const Node* const param = chosen_param_type(pick, 0, st, signature);
    if (!param || class_instance_for_type(strip_cv_ref(*param), st, body, st.instance_registry()) != &cls)
        return std::nullopt;
    MovingTemplate out;
    out.function = pick.template_decl;
    if (param->kind == NodeKind::ReferenceType && !param->children.empty()) {
        out.by_rvalue_reference = by_rvalue_reference(param);
        out.parameter_cv = top_cv_quals(*param->children[0]) & kCvConst ? 1u : 0u;
    }
    const auto kept = [&](const Node* n) -> const Node* {
        if (!n) return nullptr;
        out.storage.push_back(deep_copy(*n));
        return out.storage.back().get();
    };
    for (const auto& [name, node] : pick.template_mapping) out.mapping.emplace(name, kept(node));
    for (const auto& [name, nodes] : pick.template_pack_mapping) {
        auto& elements = out.packs[name];
        for (const Node* n : nodes) elements.push_back(kept(n));
    }
    return out;
}

const Declaration* best_constructor_if_plain(
        const Declaration& cls, const std::vector<const Node*>& args, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry, bool allow_explicit) {
    const PickResult pick = best_constructor(cls, args, st, scope, registry, allow_explicit);
    return pick.template_decl ? nullptr : pick.concrete;
}

bool function_template_signature_prunes(const Node& template_decl,
                                        const SubstitutionMap& mapping,
                                        const SubstitutionPackMap& pack_mapping,
                                        SymbolTable& st,
                                        const Scope* scope) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.size() < 2 || !template_decl.children[0]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    const Node* pl = (wrapped && wrapped->children.size() >= 3
                      && wrapped->children[2]
                      && wrapped->children[2]->kind == NodeKind::ParamList)
                         ? wrapped->children[2].get() : nullptr;
    const SubstitutionContext written_in(st.scope_for(&template_decl));
    const Node& tps = *template_decl.children[0];
    for (const auto& tp : tps.children) {
        if (!tp || tp->kind != NodeKind::TemplateNonTypeParam) continue;
        if (tp->children.empty() || !tp->children[0]) continue;
        if (signature_type_prunes(*tp->children[0], mapping, pack_mapping,
                                  st, scope, pl)) {
            return true;
        }
    }
    if (!wrapped || (wrapped->kind != NodeKind::FuncDef
                     && wrapped->kind != NodeKind::FuncDecl)) {
        return false;
    }
    if (!wrapped->children.empty() && wrapped->children[0]
        && signature_type_prunes(*wrapped->children[0], mapping,
                                 pack_mapping, st, scope, pl)) {
        return true;
    }
    if (pl) {
        for (const auto& c : pl->children) {
            if (!c || c->kind != NodeKind::ParamDecl
                || c->children.empty() || !c->children[0]) continue;
            if (signature_type_prunes(*c->children[0], mapping,
                                      pack_mapping, st, scope, pl)) {
                return true;
            }
        }
    }
    return false;
}

void collapse_function_redeclarations(
        std::vector<const Declaration*>& functions,
        const Node* call_site) {
    // #1601 r2 — the same order `filter_functions` uses (#682 first).
    if (call_site) drop_declarations_after(functions, *call_site);
    drop_forward_redeclarations(functions);
}

bool function_template_definition_of(const Declaration* decl,
                                     const Declaration* def) {
    if (!decl || !def || decl == def) return false;
    if (!decl->is_template || !def->is_template) return false;
    if (!decl->ast_node || decl->ast_node->kind != NodeKind::FuncDecl
        || !def->ast_node || def->ast_node->kind != NodeKind::FuncDef) {
        return false;
    }
    // The collapse's forward-declaration arm compares the parameter
    // lists only; the return type and the associated constraints are
    // the rest of a template's signature ([temp.over.link]/4).
    if (!function_return_types_equal(decl, def, nullptr)) return false;
    if (!function_constraints_equivalent(decl, def)) return false;
    std::vector<const Declaration*> pair{decl, def};
    drop_forward_redeclarations(pair);
    return pair.size() == 1 && pair[0] == def;
}

// The template-winner tail shared by `call_operator_for_object_call` and
// `call_operator_for_object_expression`: `pick` has a template winner,
// `outer` is the class-template instance that owns it (or null).
static const Declaration* object_call_template_winner(
        const PickResult& pick, const Declaration* outer, SymbolTable& st,
        const InstanceRegistry& registry);

const Declaration* call_operator_for_object_call(
        const Declaration& var,
        const std::vector<const Node*>& args,
        SymbolTable& st,
        const Scope* scope,
        const InstanceRegistry* registry) {
    // The candidate set `resolve_callee` builds for the same call — the
    // ONE collector — ranked by the ONE picker (constraints included).
    std::vector<const Declaration*> ops;
    if (!collect_object_call_operators(st, var, scope, ops, registry)) {
        return nullptr;
    }
    ObjectArg object;
    const bool object_known = variable_object_arg(var, scope, object, st);
    PickResult pick = pick_best(ops, args, st, scope, nullptr, registry,
                                nullptr, object_known ? &object : nullptr);
    if (pick.concrete) return pick.concrete;
    if (!registry || !pick.template_decl
        || !pick.template_decl->template_decl_node) {
        return nullptr;
    }
    return object_call_template_winner(
        pick, object_call_outer_class_instance(st, *registry, var), st,
        *registry);
}

// #2661 — see overload.h.
const Declaration* call_operator_for_object_expression(
        const Node& object,
        const std::vector<const Node*>& args,
        SymbolTable& st,
        const Scope* scope,
        const InstanceRegistry* registry) {
    NodePtr object_type = infer_type(object, st, scope, registry);
    if (!object_type) return nullptr;
    const Node* t = &strip_cv_ref(*object_type);
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
        && t->kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    // The same collector and picker `resolve_object_expression_call`
    // pins the call with, so the type read here is the pin's.
    std::vector<const Declaration*> ops;
    if (!collect_call_operators_of_type(st, t, scope, registry, ops)) {
        return nullptr;
    }
    ObjectArg object_arg;
    const bool object_known =
        expression_object_arg(object, scope, object_arg, &st);
    PickResult pick = pick_best(ops, args, st, scope, nullptr, registry,
                                nullptr, object_known ? &object_arg : nullptr);
    if (pick.concrete) return pick.concrete;
    if (!pick.template_decl) {
        // No ranking: an argument the inference cannot type yet (no
        // type, or an undeduced `auto` one) leaves every candidate
        // unranked. The member-call arm of `infer_type` keeps its lone
        // concrete candidate then (`s.fobj.operator()(args)` spelled out
        // answers it), so this spelling does too — but only a LONE
        // non-template `operator()` (a closure's), whose selection no
        // argument can change in a well-formed call. A class with a
        // conversion function may also offer SURROGATE call functions
        // ([over.call.object]/2: one per conversion to a pointer or
        // reference to function), which an unranked argument could pick
        // instead, so the lone `operator()` is kept only when the class
        // and its bases declare no conversion function at all — or for
        // a closure, whose only conversion (a captureless one's, to a
        // pointer to function) has its `operator()`'s own signature.
        const Declaration* cls =
            class_decl_for_type(*object_type, st, scope, registry);
        if (!cls
            || (!verdict_is_closure_class(cls)
                && !class_has_no_conversion_function(*cls, 0, &st,
                                                     registry))) {
            return nullptr;
        }
        bool untyped_arg = false;
        for (const Node* a : args) {
            if (!a) continue;
            NodePtr at = infer_type(*a, st, scope, registry);
            if (!at || type_contains_auto_anchor(*at)) {
                untyped_arg = true;
                break;
            }
        }
        const Declaration* lone = nullptr;
        for (const Declaration* d : ops) {
            if (!d || d->is_template || (lone && lone != d)) return nullptr;
            lone = d;
        }
        return untyped_arg ? lone : nullptr;
    }
    if (!registry || !pick.template_decl->template_decl_node) {
        return nullptr;
    }
    return object_call_template_winner(
        pick, outer_class_instance_of_type(st, *registry, t, scope), st,
        *registry);
}

namespace overload_internal {
void complete_deduced_arguments(SubstitutionMap& mapping, SubstitutionPackMap& pack_mapping,
                                std::vector<NodePtr>& storage, const target::TargetInfo& ti) {
    const auto complete = [&](const Node*& node) {
        NodePtr full = node ? complete_defaulted_template_args(*node, ti) : nullptr;
        if (!full) return;
        storage.push_back(std::move(full));
        node = storage.back().get();
    };
    for (auto& [name, node] : mapping) complete(node);
    for (auto& [name, elems] : pack_mapping)
        for (auto& e : elems) complete(e);
}
}  // namespace overload_internal

static const Declaration* object_call_template_winner(
        const PickResult& pick, const Declaration* outer, SymbolTable& st,
        const InstanceRegistry& registry) {
    // A template winner is answered only by the instance the resolver
    // ALREADY filed for exactly this key; `infer_type` never
    // materialises (#854). No instance = no answer NOW, and the use
    // site stays untyped — loud through the census / `require_typed`,
    // never a guess from the primary's `auto`.
    const Node& tdecl = *pick.template_decl->template_decl_node;
    if (const Declaration* hit = find_existing_instance(
            tdecl, pick.template_mapping, pick.template_pack_mapping,
            outer, st, registry)) {
        return hit;
    }
    std::vector<NodePtr> completed;
    SubstitutionMap mapping = pick.template_mapping;
    SubstitutionPackMap pack_mapping = pick.template_pack_mapping;
    overload_internal::complete_deduced_arguments(mapping, pack_mapping, completed, st.target_info());
    if (!completed.empty()) {
        if (const Declaration* hit = find_existing_instance(
                tdecl, mapping, pack_mapping, outer, st, registry)) {
            return hit;
        }
    }
    // #1618 — but the program NEEDS it: [dcl.spec.auto.general]/12 —
    // a use of a function with a deduced return type (here inside a
    // `decltype` operand an alias template expanded, `iterator_t<V> =
    // decltype(ranges::begin(declval<V&>()))`) instantiates its
    // definition to learn that type, whether or not anything else
    // calls it. The key is fully concrete (a dependent argument never
    // reaches this line: the caller cuts it, and the request below
    // asks `request_key_is_dependent` as every request site does), so
    // RECORD the request; the resolve fixpoint files it through the
    // ONE request path at a safe point, and the next inference of the
    // same call finds the instance above.
    if (defer_object_call_request(st, tdecl, mapping, pack_mapping, outer)) note_class_request_waited_for();
    return nullptr;
}

// #1618 — the recorded requests and the keys ever recorded. A key
// enters `seen` once and never leaves it, so a request whose
// materialisation failed (pruned, refused, depth) is not raised again
// by the next inference of the same call — no per-node retry loop.
struct ObjectCallRequestQueue {
    struct Request {
        const Node* template_decl = nullptr;
        const Declaration* outer = nullptr;
        // Owned copies: the picker's mapping borrows nodes whose
        // lifetime is the inference call's.
        std::vector<std::pair<std::string_view, NodePtr>> mapping;
        std::vector<std::pair<std::string_view, std::vector<NodePtr>>>
            pack_mapping;
        // #2845 — filed one level below the instance whose body raised it
        // (#1701), so a chain of new keys meets the depth cap.
        int depth = 1;
        std::string key;
    };
    std::vector<Request> pending;
    std::unordered_set<std::string> seen;
    // #2845 — the keys of `pending`, so a second request for a key not yet
    // drained still answers "pending" (`defer_object_call_request`'s
    // result) while one already drained does not.
    std::unordered_set<std::string> pending_keys;
};

bool defer_object_call_request(SymbolTable& st,
                               const Node& template_decl,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_mapping,
                               const Declaration* outer) {
    if (!outer && instantiate_internal::request_needs_outer_instance(template_decl, st)) return false;
    if (request_key_is_dependent(mapping, pack_mapping)) return false;
    // The dedup key: the template, the enclosing instance and the
    // canonical spelling of every binding, in name order. A binding
    // the engine cannot spell has no identity to dedupe on — no
    // request (it would be a key `materialize_one` refuses anyway).
    std::vector<std::pair<std::string_view, const Node*>> single(
        mapping.begin(), mapping.end());
    std::sort(single.begin(), single.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<std::string_view, std::vector<const Node*>>>
        packs(pack_mapping.begin(), pack_mapping.end());
    std::sort(packs.begin(), packs.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string key = std::to_string(
        reinterpret_cast<std::uintptr_t>(&template_decl));
    key += '@';
    key += std::to_string(reinterpret_cast<std::uintptr_t>(outer));
    for (const auto& [name, node] : single) {
        if (!node) return false;
        key += '|';
        key += name;
        key += '=';
        if (!canonical::spell(*node, key, st.target_info())) return note_nameless_request();
    }
    for (const auto& [name, elems] : packs) {
        key += '|';
        key += name;
        key += "=...";
        for (const Node* e : elems) {
            if (!e) return false;
            key += ',';
            if (!canonical::spell(*e, key, st.target_info())) return note_nameless_request();
        }
    }
    auto& q = st.object_call_requests();
    if (!q) q = std::make_shared<ObjectCallRequestQueue>();
    if (!q->seen.insert(key).second) return q->pending_keys.count(key) != 0;
    q->pending_keys.insert(key);
    ObjectCallRequestQueue::Request r;
    r.key = key;
    r.template_decl = &template_decl;
    r.outer = outer;
    r.depth = enclosing_instance_depth() + 1;
    for (const auto& [name, node] : single) {
        r.mapping.emplace_back(name, deep_copy(*node));
    }
    for (const auto& [name, elems] : packs) {
        std::vector<NodePtr> owned;
        for (const Node* e : elems) owned.push_back(deep_copy(*e));
        r.pack_mapping.emplace_back(name, std::move(owned));
    }
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[object-call-request] defer %s\n",
                     key.c_str());
    }
    q->pending.push_back(std::move(r));
    return true;
}

bool has_object_call_requests(SymbolTable& st) {
    const auto& q = st.object_call_requests();
    return q && !q->pending.empty();
}

int drain_object_call_requests(SymbolTable& st,
                               InstanceRegistry& registry,
                               Diagnostics& diagnostics) {
    auto& q = st.object_call_requests();
    if (!q || q->pending.empty()) return 0;
    std::vector<ObjectCallRequestQueue::Request> batch;
    batch.swap(q->pending);
    // One collection of what the root declares serves the whole batch.
    const semantics::FoldMapWindow fold_maps(st, "drain_object_call_requests");
    const std::size_t before = registry.entries().size();
    // A class whose specialization is chosen by a constraint that asks for another class waits for
    // that one, unless nothing else gets on.
    std::vector<ObjectCallRequestQueue::Request> waiting;
    const auto serve = [&](const ObjectCallRequestQueue::Request& r, bool* asks) {
        SubstitutionMap mapping;
        for (const auto& [name, node] : r.mapping) {
            mapping[name] = node.get();
        }
        SubstitutionPackMap pack_mapping;
        for (const auto& [name, elems] : r.pack_mapping) {
            auto& v = pack_mapping[name];
            for (const auto& e : elems) v.push_back(e.get());
        }
        // The ONE request path — the same call the resolver's
        // `materialise_pick_with_outer` makes for an ordinary call.
        instantiate_on_demand(*r.template_decl, mapping, pack_mapping,
                              r.outer, st, registry, diagnostics, r.depth,
                              /*max_depth=*/1024, asks);
    };
    for (auto& r : batch) {
        bool asks = false;
        q->pending_keys.erase(r.key);
        serve(r, &asks);
        if (!asks) continue;
        q->pending_keys.insert(r.key);
        waiting.push_back(std::move(r));
    }
    if (registry.entries().size() == before && q->pending.empty()) {
        for (const auto& r : waiting) {
            q->pending_keys.erase(r.key);
            serve(r, nullptr);
        }
    } else {
        std::move(waiting.begin(), waiting.end(), std::back_inserter(q->pending));
    }
    return static_cast<int>(registry.entries().size() - before);
}

// #1939 — the USER-DEFINED leg of [meta.rel]/5 (`is_convertible<From,
// To>`: `To test() { return declval<From>(); }` well-formed), asked of
// types the caller has already resolved: `from_cls` / `to_cls` are the
// class Declarations of the (cv- and reference-stripped) From / To, or
// null for a non-class side; `src_lvalue` / `src_const` are the value
// category and constness of the source EXPRESSION `declval<From>()`.
// True when
//   (a) From declares a non-explicit conversion function CALLABLE on
//       that expression (its implicit object parameter: a non-const
//       member refuses a const source, a `&`-qualified one an rvalue, a
//       `&&`-qualified one an lvalue — [over.match.funcs]/4) whose
//       result converts to To by a STANDARD conversion sequence
//       ([over.match.copy]/1.2), and it is the ONE best such function:
//       a deleted one takes part ([dcl.fct.def.delete]/2) and two in one
//       rank band (`operator int` / `operator double` to `long`) are
//       ambiguous — both ill-formed, so false;
//   (b) To has a converting constructor chosen for that expression —
//       `converting_ctor_accepts` with the source shape, the same
//       statement `user_defined_conversion` ranks overloads with.
// `to_lvalue_ref` — To is a NON-CONST lvalue reference to `to_type`:
// only a conversion function returning an lvalue reference to a
// reference-compatible type binds it ([dcl.init.ref]/5.1.2); no
// constructor does (its result is a prvalue).
// Templates deduce their parameters before ranking; conversion functions
// retain the complete substituted identity without instantiating a body.
// Competition between a converting constructor and a conversion function
// remains outside this one-sided query.
// A class body the parser left with a bare `OperatorName` child — an
// `operator T` member that never folded into a FuncDecl / FuncDef
// (`operator int() const = delete;`, `operator int() &` — filed with
// #1939) and so is declared NOWHERE. Its conversion functions cannot
// be enumerated, so no answer read from them is provable.
bool class_has_unfolded_operator_member(const Declaration& cls) {
    if (!cls.ast_node) return false;
    for (const auto& c : cls.ast_node->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& m : c->children) {
            if (m && m->kind == NodeKind::OperatorName) return true;
        }
    }
    return false;
}

// See overload.h.
bool derives_from(const Declaration* derived, const Declaration* base, SymbolTable& st) {
    return is_derived_from(derived, base) || concrete_base_relation(derived, base, st) != BaseRelation::None;
}

BaseRelation concrete_base_relation(const Declaration* cls, const Declaration* base,
                                    SymbolTable& st) {
    std::vector<std::vector<const Declaration*>> subobjects;
    bool accessible_path = false;
    auto visit = [&](auto& self, const Declaration* c,
                     const std::vector<const Declaration*>& chain,
                     bool accessible) -> void {
        if (!c || chain.size() > 16 || subobjects.size() > 16) return;
        if (c == base) {
            if (std::find(subobjects.begin(), subobjects.end(), chain) == subobjects.end()) {
                subobjects.push_back(chain);
            }
            accessible_path = accessible_path || accessible;
            return;
        }
        const auto bases = concrete_member_bases(c, st, st.instance_registry());
        const auto facts = semantics::base_specifier_facts(c);
        for (std::size_t i = 0; i < bases.size(); ++i) {
            std::vector<const Declaration*> next;
            if (i >= facts.size() || !facts[i].is_virtual) next = chain;
            next.push_back(bases[i]);
            self(self, bases[i], next,
                 accessible && (i >= facts.size() || facts[i].is_public));
        }
    };
    visit(visit, cls, {cls}, true);
    if (subobjects.empty()) return BaseRelation::None;
    return subobjects.size() > 1 ? BaseRelation::Ambiguous
        : accessible_path ? BaseRelation::Convertible : BaseRelation::Inaccessible;
}

bool base_conversion_refused(const Declaration* cls, const Declaration* base, SymbolTable& st,
                             const Scope* from) {
    const BaseRelation relation = concrete_base_relation(cls, base, st);
    return relation == BaseRelation::Ambiguous
        || (relation == BaseRelation::Inaccessible && context_is_unprivileged(*cls, from));
}

bool constructor_may_take_derived(const Declaration& cls, const Declaration& derived, SymbolTable& st) {
    const std::vector<const Declaration*> constructors = class_constructor_candidates(cls, &st);
    return std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* c) {
        if (!c || c->is_template) return c != nullptr;
        const Node* const p = param_type_at(*c, 0);
        const Declaration* const taken = p ? class_decl_for_type(strip_cv_ref(*p), st, c->owning_scope, st.instance_registry())
                                           : nullptr;
        return taken && taken != &cls && (taken == &derived || derives_from(&derived, taken, st));
    });
}

bool converts_to_a_barred_base(const Node& from, const Scope* from_scope, const Node& to, const Scope* to_scope,
                               SymbolTable& st, const Scope* access) {
    const auto bare = [&](const Node* n, const Scope* at) {
        for (int hop = 0; n && hop < 16; ++hop) {
            const Node* const next = peel_type_alias_chain(ast_helpers::peel_cv(n), st, at, st.instance_registry());
            if (next == n) break;
            n = next;
        }
        return n;
    };
    const auto inner = [&](const Node* n, const Scope* at) {
        return n && !n->children.empty() ? bare(n->children[0].get(), at) : nullptr;
    };
    const Node *f = bare(&from, from_scope), *t = bare(&to, to_scope);
    if (f && f->kind == NodeKind::ReferenceType) f = inner(f, from_scope);
    if (t && t->kind == NodeKind::ReferenceType) t = inner(t, to_scope);
    if (t && t->kind == NodeKind::PointerType) {
        if (!f || (f->kind != NodeKind::PointerType && f->kind != NodeKind::ArrayType)) return false;
        f = inner(f, from_scope);
        t = inner(t, to_scope);
    }
    const auto class_of = [&](const Node* n, const Scope* at) -> const Declaration* {
        if (!n || tree_has_dependent_name_ref(*n)) return nullptr;
        const Declaration* const d = class_instance_for_type(*n, st, at, st.instance_registry());
        return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl ? d : nullptr;
    };
    const Declaration *const cls = class_of(f, from_scope), *const base = cls ? class_of(t, to_scope) : nullptr;
    return base && base != cls && base_conversion_refused(cls, base, st, access);
}

bool concrete_base_convertible(const Declaration* cls, const Declaration* base,
                               SymbolTable& st) {
    return concrete_base_relation(cls, base, st) == BaseRelation::Convertible;
}

// `tie`: no one of several conversion functions is the best. `none`: there is none, and one of the
// class is for another object.
// `refused`: the conversion function or constructor that is the best one and cannot be used, deleted
// or not public. The answer is false then.
// `binds`: a reference `to_type` is bound to what one of the functions of the class yields.
// Do `a`, written in the scope `sa`, and `b`, written in `sb`, name one type?
bool one_type_in_two_scopes(const Node& a, const Scope* sa, const Node& b, const Scope* sb, SymbolTable& st) {
    const Node* const x = peel_type_alias_chain(&a, st, sa, st.instance_registry());
    const Node* const y = peel_type_alias_chain(&b, st, sb, st.instance_registry());
    if (!x || !y || x->kind != y->kind) return false;
    switch (x->kind) {
    case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::QualifiedType:
        return (x->kind != NodeKind::ReferenceType || x->punct_id == y->punct_id)
            && (x->kind != NodeKind::QualifiedType || x->keyword_id == y->keyword_id) && x->children.size() == 1
            && y->children.size() == 1 && x->children[0] && y->children[0]
            && one_type_in_two_scopes(*x->children[0], sa, *y->children[0], sb, st);
    case NodeKind::BuiltinType:
        return builtin_param_types_same(x, y, st.target_info()).value_or(false);
    case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId: {
        const Declaration* const named = class_decl_for_type(*x, st, sa, st.instance_registry());
        return named && !named->template_decl_node
            && named == class_decl_for_type(*y, st, sb, st.instance_registry());
    }
    default:
        return false;
    }
}

// See overload_internal.h.
NodePtr overload_internal::closure_function_pointer(const Node& from, const Declaration& cls, const Node& to,
                                                    SymbolTable& st, const Scope* scope, bool* guessed) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (NodePtr plain = closure_pointer_type(from, from, st, scope, registry)) return plain;
    const Declaration* const op = closure_call_operator(cls);
    if (!op || !op->is_template || !op->template_decl_node || !cls.ast_node
        || cls.ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available) return nullptr;
    bool of_member = false;
    const Node* const wanted = w73_over_over::target_function_type(&to, st, scope, registry, &of_member);
    const Node* const written = template_wrapped_decl(*op->template_decl_node);
    const Node* returns = nullptr;
    std::vector<const Node*> params;
    if (!wanted || of_member || !written || written->children.empty() || !written->children[0]
        || !w73_over_over::split_function_type(*wanted, returns, params)
        || !w73_over_over::deduce_from_target(*op, nullptr, wanted, st, nullptr, nullptr)) return nullptr;
    auto pointer = std::make_unique<Node>();
    pointer->kind = NodeKind::PointerType;
    pointer->start_loc = from.start_loc;
    pointer->end_loc = from.end_loc;
    pointer->children.push_back(deep_copy(*wanted));
    if (type_contains_auto_anchor(*written->children[0])) {
        auto call = std::make_unique<Node>();
        call->kind = NodeKind::CallExpr;
        call->start_loc = from.start_loc;
        call->end_loc = from.end_loc;
        call->children.push_back(declval_expression(*named_class(cls, from)));
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::ArgList;
        for (const Node* const p : params) args->children.push_back(declval_expression(*p));
        call->children.push_back(std::move(args));
        UnevaluatedOperandScope unevaluated(scope);
        NodePtr returned = infer_type(*call, st, scope, registry);
        if (returned && !type_contains_auto_anchor(*returned) && !tree_has_dependent_name_ref(*returned))
            pointer->children[0]->children[0] = std::move(returned);
        else if (guessed) *guessed = true;
    }
    return pointer;
}

bool select_user_conversion(const Node& from_type,
                     const Declaration* from_cls,
                     const Node& to_type,
                     const Declaration* to_cls,
                     SymbolTable& st,
                     const Scope* scope,
                     bool src_lvalue,
                     bool src_const,
                     bool to_lvalue_ref,
                     bool allow_explicit,
                     const Declaration** selected_conversion,
                     bool ranking,
                     int* second_standard_rank,
                     NodePtr* selected_result,
                     std::string* specialization_identity,
                     bool* undecided,
                     const Declaration** refused,
                     bool* tie, bool* none, bool* binds) {
    if (selected_result) selected_result->reset();
    if (specialization_identity) specialization_identity->clear();
    if (second_standard_rank) *second_standard_rank = kRankIncompat;
    if (selected_conversion) *selected_conversion = nullptr;
    if (from_cls && from_cls->kind == DeclKind::Type
        && from_cls->introduced_scope) {
        if (class_has_unfolded_operator_member(*from_cls)) return false;
        const Scope& cs = *from_cls->introduced_scope;
        const Scope* from_scope = scope ? scope : from_cls->owning_scope;
        // The conversion of a closure to a pointer to function ([expr.prim.lambda.closure]/8), which
        // the lowered class does not declare: a caller that asks for the function gets no answer here.
        if (!to_cls && !selected_conversion && verdict_is_closure_class(from_cls)) {
            if (NodePtr function = closure_function_pointer(from_type, *from_cls, to_type, st, from_scope)) {
                const int second = to_lvalue_ref ? kRankIncompat
                    : argument_standard_rank(*function, to_type, refbind::Category::PRValue, st, from_scope, from_scope);
                if (second < 0) return false;
                if (second_standard_rank) *second_standard_rank = second;
                if (selected_result) *selected_result = std::move(function);
                return true;
            }
        }
        struct Choice {
            const Declaration* decl = nullptr;
            NodePtr result;
            std::string specialization;
            int tail = kRankIncompat;
            int object = kRankExact;
            ObjectBinding bound;
            StandardSequence second;
            int binds = 0;    // `to_type` binds to what the function returns: 2, or to an rvalue for `const T&`: 1
        };
        std::vector<Choice> choices;
        // The functions that a reference asks first ([over.match.ref]/1): those that yield an lvalue for
        // `const T&`, those that yield an object or an rvalue for `T&&` and next for `const T&`.
        const Node* const reference = ast_helpers::peel_cv(&to_type);
        const Node* const referent = reference->kind == NodeKind::ReferenceType && !reference->children.empty()
            ? reference->children[0].get() : nullptr;
        bool unread = false, other_object = false;
        const bool to_rvalue = referent && reference->punct_id == PunctuatorId::LogicalAnd;
        bool unbound = false;   // `operator const int&()` for `int&&` may be the best one, and binds nothing
        ObjectArg object;
        object.is_const = src_const;
        object.is_volatile = value_category::is_cv_qualified_type(
            &from_type, KeywordId::Volatile, [&](const Node& n) {
                const Node* a = alias_target_type(n, st, from_scope);
                return a ? deep_copy(*a) : nullptr;
            });
        object.is_rvalue = !src_lvalue;
        // Gather spellings through the base graph, then let the shared
        // member lookup own hiding, public access and diamond ambiguity.
        std::vector<std::string_view> conversion_names;
        std::unordered_set<const Declaration*> seen_classes;
        std::vector<const Declaration*> pending{from_cls};
        while (!pending.empty()) {
            const Declaration* cls = pending.back();
            pending.pop_back();
            if (!cls || !seen_classes.insert(cls).second) continue;
            if (const Scope* body = probe_class_body_scope(*cls)) {
                for (const Declaration* d : declarations_in_order(*body, "operator "))
                    if (std::find(conversion_names.begin(), conversion_names.end(), d->name) == conversion_names.end())
                        conversion_names.push_back(d->name);
            }
            // The INSTANCE of a base written as a template-id: its
            // primary's `operator T&` names no type.
            for (const Declaration* base :
                 concrete_member_bases(cls, st, st.instance_registry())) {
                pending.push_back(base);
            }
        }
        std::vector<Declaration*> found_functions;
        for (std::string_view name : conversion_names) {
            std::vector<Declaration*> candidates;
            class_own_member_set(&cs, name, candidates);
            if (candidates.empty()) {
                std::vector<MemberSubobject> found;
                if (find_member_subobjects(from_cls, name, st, found)) {
                    unread |= found.size() != 1;
                    if (found.size() != 1) continue;
                    candidates = *found[0].members;
                } else {
                    bool ambiguous = false, undecided = false;
                    collect_class_base_members(from_cls, name, candidates,
                                               ambiguous, &undecided);
                    unread |= ambiguous || undecided;
                    if (ambiguous || undecided) continue;
                }
            }
            found_functions.insert(found_functions.end(), candidates.begin(), candidates.end());
        }
        // `operator INT()` hides the `operator int()` of a base: they convert to one type
        // ([class.conv.fct]/7), whatever the lookup of a name says.
        const auto hidden = [&](const Declaration* d) {
            const auto type_of = [](const Declaration* f) {
                return f && f->ast_node && !f->is_template && !f->ast_node->children.empty()
                    ? f->ast_node->children[0].get() : nullptr;
            };
            const Declaration* const of = d && d->owning_scope ? d->owning_scope->owning_decl : nullptr;
            return of && of != from_cls && type_of(d)
                && std::any_of(found_functions.begin(), found_functions.end(), [&](const Declaration* own) {
                       const Declaration* const by = own && own->owning_scope ? own->owning_scope->owning_decl : nullptr;
                       return by && by != of && own->name != d->name && type_of(own) && is_derived_from(by, of)
                           && one_type_in_two_scopes(*type_of(own), own->owning_scope, *type_of(d), d->owning_scope, st); });
        };
        {
            for (const Declaration* d : found_functions) {
                if (hidden(d)) continue;
                unread |= !d || d->is_template;
                if (!d || d->kind != DeclKind::Function) continue;
                if ((!allow_explicit && d->is_explicit) || !d->ast_node || conversion_refused(*d, st)) continue;
                const Node& fn = *d->ast_node;
                if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
                    continue;
                }
                if (fn.children.empty() || !fn.children[0]) continue;
                const int obj = object_param_rank(*d, object);
                other_object |= obj == kRankIncompat;
                if (obj == kRankIncompat) continue;
                const Node* result = conversion_call_result_type(*fn.children[0], st, d->owning_scope);
                unread |= !result;
                if (!result) continue;
                NodePtr specialized_result;
                std::string specialization;
                if (d->is_template && d->template_decl_node) {
                    const Node& td = *d->template_decl_node;
                    if (td.children.empty() || !td.children[0]) continue;
                    const Node& parameters = *td.children[0];
                    std::unordered_set<std::string_view> names;
                    for (const auto& parameter : parameters.children)
                        if (parameter) names.insert(ast_helpers::template_param_name(*parameter));
                    SubstitutionMap mapping;
                    SubstitutionPackMap packs;
                    std::vector<NodePtr> storage;
                    // [temp.deduct.conv]: references are removed before
                    // deduction, and top-level cv of a value target is ignored.
                    const Node* pattern = ast_helpers::peel_cv(result);
                    const bool reference_result = pattern && pattern->kind == NodeKind::ReferenceType;
                    if (reference_result && !pattern->children.empty()) pattern = pattern->children[0].get();
                    const Node* target = ast_helpers::peel_cv(&to_type);
                    const bool reference_target = target && target->kind == NodeKind::ReferenceType;
                    if (reference_target && !target->children.empty()) target = target->children[0].get();
                    // A value conversion initializes a temporary of the
                    // referent type; reference conversions retain its cv.
                    if (!reference_result || !reference_target) target = ast_helpers::peel_cv(target);
                    if (!pattern || !target) continue;
                    if (!deduce_pattern_public(*pattern, *target, names,
                            mapping, storage, st.target_info(), false, &packs)) {
                        mapping.clear(); packs.clear(); storage.clear();
                        const Node* unqualified = ast_helpers::peel_cv(target);
                        if (!reference_target || unqualified == target || !unqualified
                            || !deduce_pattern_public(*pattern, *unqualified, names, mapping,
                                storage, st.target_info(), false, &packs)) continue;
                    }
                    bool complete = true;
                    for (const auto& parameter : parameters.children) {
                        if (!parameter) { complete = false; break; }
                        const std::string_view name = ast_helpers::template_param_name(*parameter);
                        if (!mapping.count(name)) {
                            const Node* def = ast_helpers::template_param_default(*parameter);
                            if (parameter->is_pack || !def) { complete = false; break; }
                            auto value = substitute(*def, mapping, packs, st.target_info());
                            if (!value.ok || !value.tree) { complete = false; break; }
                            storage.push_back(std::move(value.tree));
                            mapping[name] = storage.back().get();
                        }
                        specialization += '|';
                        // #3143 r2 — `T V`: what `T` is bound to.
                        const std::size_t tj = canonical::nttp_param_type_index(
                            parameter.get(), &parameters);
                        const Node* type_binding = nullptr;
                        if (tj != SIZE_MAX) {
                            auto bit = mapping.find(ast_helpers::template_param_name(
                                *parameters.children[tj]));
                            if (bit != mapping.end()) type_binding = bit->second;
                        }
                        NodePtr reduced_binding;
                        type_binding = reduced_type_binding(type_binding, st, reduced_binding);
                        if (!mapping[name]) { complete = false; break; }
                        if (!canonical::spell_nttp_argument(*mapping[name], *parameter,
                                specialization, st.target_info(), type_binding)) {
                            const std::size_t pre = specialization.size();
                            if (!canonical::spell(*mapping[name], canonical::registry_key(st.target_info()),
                                    specialization, canonical::Pos::Arg)) { complete = false; break; }
                            canonical::respell_enumerator_by_value(specialization, pre,
                                parameter.get(), type_binding, st.target_info());
                        }
                    }
                    if (!complete || request_key_is_dependent(mapping, packs)) continue;
                    const SubstitutionContext written_in(written_scope(*d, st));
                    if (d->associated_constraints() && !evaluate_associated_constraints(d->associated_constraints(), mapping, packs, st, d->owning_scope).satisfied)
                        continue;
                    auto sub = substitute(*result, mapping, packs, st.target_info());
                    if (!sub.ok || !sub.tree) continue;
                    specialized_result = std::move(sub.tree);
                    result = specialized_result.get();
                }
                const Node& ret = *result;
                if (d->is_explicit) {
                    const Node* rt = unwrap_type_for_probe(&ret);
                    const Node* tt = unwrap_type_for_probe(&to_type);
                    const Declaration* rc = rt ? probe_resolve_class_decl(*rt, st, &cs) : nullptr;
                    const Declaration* tc = tt ? probe_resolve_class_decl(*tt, st, scope) : nullptr;
                    if (rc || tc) {
                        if (!rc || rc != tc) continue;
                    } else {
                        // #2889 — [over.match.conv]/1: for a non-class
                        // target, a direct-initialisation also takes an
                        // explicit conversion function yielding the
                        // target type or one a qualification conversion
                        // turns into it (`explicit operator int()` for
                        // `int t(s)`), never one a further promotion or
                        // conversion would need.
                        if (!rt || !tt) continue;
                        const int q = conversion_rank(*rt, *tt, st, from_scope,
                            &cs, /*allow_udc=*/false, refbind::Category::Unknown);
                        if (q == kRankIncompat || q > kRankCvAdjust) continue;
                    }
                }
                int r;
                if (to_lvalue_ref) {
                    const ProbeRefShape rs = probe_ref_shape(ret);
                    if (!rs.is_ref || rs.is_rvalue_ref) continue;
                    const Node* rt = unwrap_type_for_probe(&ret);
                    if (!rt) continue;
                    if (rs.is_const && !probe_ref_shape(to_type).is_const) {
                        continue;
                    }
                    r = conversion_rank(*rt, *unwrap_type_for_probe(&to_type),
                                        st, from_scope, &cs,
                                        /*allow_udc=*/false,
                                        refbind::Category::Unknown);
                    if (r == kRankIncompat || r > kRankCvAdjust) {
                        // [dcl.init.ref]/5.1.2: reference-compatible is
                        // also a base of the class returned (`operator
                        // D&()` binds a `B&`).
                        const Declaration* rc = class_instance_for_type(
                            strip_cv_ref(*rt), st, &cs, st.instance_registry());
                        const Declaration* tc = class_instance_for_type(
                            strip_cv_ref(to_type), st, scope, st.instance_registry());
                        if (r == kRankIncompat || !rc || !tc || rc == tc
                            || !concrete_base_convertible(rc, tc, st)) {
                            continue;
                        }
                    }
                    // #2172 — the band is not the binding: a returned
                    // `int*&` does not bind `const int*&`.
                    {
                        const Node& tr = to_type.kind == NodeKind::ReferenceType
                                && !to_type.children.empty()
                                && to_type.children[0]
                            ? *to_type.children[0] : to_type;
                        // `operator volatile A&()` gives no `A&`.
                        if (ret.kind == NodeKind::ReferenceType && !ret.children.empty() && ret.children[0]
                            && (top_cv_quals(*ret.children[0]) & ~top_cv_quals(tr)) != 0) continue;
                        const RefBinding rb = classify_reference_binding(
                            ret, tr, st, from_scope, &cs);
                        if (rb == RefBinding::RelatedNotCompatible
                            || rb == RefBinding::Unrelated) {
                            continue;
                        }
                    }
                } else {
                    // The conversion function's CALL is the source of
                    // the second standard conversion: its category is
                    // its declared return type's ([expr.call]/14).
                    refbind::Category ret_cat = refbind::Category::Unknown;
                    switch (value_category::return_type_category(&ret)) {
                    case value_category::OpCallCategory::LValue:
                        ret_cat = refbind::Category::LValue; break;
                    case value_category::OpCallCategory::XValue:
                        ret_cat = refbind::Category::XValue; break;
                    case value_category::OpCallCategory::PRValue:
                        ret_cat = refbind::Category::PRValue; break;
                    case value_category::OpCallCategory::Builtin: break;
                    }
                    r = conversion_rank(ret, to_type, st, from_scope, &cs,
                                        /*allow_udc=*/false, ret_cat);
                    unbound |= r == kRankIncompat && to_rvalue && ret_cat == refbind::Category::LValue;
                }
                if (r == kRankIncompat) continue;
                StandardSequence second = sequence_from_result(
                    ret, to_type, st, d->owning_scope, scope ? scope : from_cls->owning_scope);
                if (second.state == StandardSequence::State::NotViable) {
                    unbound |= to_rvalue && probe_ref_shape(ret).is_ref && !probe_ref_shape(ret).is_rvalue_ref;
                    continue;
                }
                // /4.2, /4.3 order conversions from one type.
                if (second.state == StandardSequence::State::Viable && second.yields.scalar_core())
                    second.rank -= second.rank % 10;
                if (ranking) return true;
                // [over.match.best]/2.1 before 2.2: the implicit object
                // binding decides first — a non-const source binds a
                // non-const member's object parameter better than a
                // `const` one's ([over.ics.rank]/3.2.6) — and the second
                // standard conversion's rank band only breaks a tie.
                Choice choice;
                choice.decl = d;
                choice.result = deep_copy(ret);
                choice.specialization = specialization;
                choice.tail = r;
                choice.object = obj;
                const MemberRefQual qualifier = member_ref_qual(d);
                choice.bound.adds_const = d->is_const_method && !object.is_const;
                choice.bound.ref = qualifier == MemberRefQual::None ? ObjectBinding::Ref::None
                    : qualifier == MemberRefQual::Lvalue ? ObjectBinding::Ref::Lvalue : ObjectBinding::Ref::Rvalue;
                choice.second = std::move(second);
                if (referent) {
                    const ProbeRefShape rs = probe_ref_shape(ret);
                    const Declaration* const rc = class_instance_for_type(strip_cv_ref(ret), st, &cs, st.instance_registry());
                    const Declaration* const tc = class_instance_for_type(strip_cv_ref(*referent), st, scope, st.instance_registry());
                    const bool compatible = rc && tc
                        ? (rc == tc || concrete_base_convertible(rc, tc, st))
                              && (top_cv_quals(ret) & ~top_cv_quals(*referent)) == 0
                        : classify_reference_binding(ret, *referent, st, from_scope, &cs) == RefBinding::Compatible;
                    const bool lvalue = rs.is_ref && !rs.is_rvalue_ref, to_lvalue = reference->punct_id == PunctuatorId::Amp;
                    // g++ and clang++ do not ask first for a value of no class.
                    choice.binds = !compatible || !(rc || rs.is_ref) ? 0 : lvalue == to_lvalue ? 2
                        : to_lvalue && top_cv_quals(*referent) == kCvConst ? 1 : 0;
                }
                choices.push_back(std::move(choice));
            }
        }
        int asked = 0;
        for (const Choice& c : choices) asked = std::max(asked, c.binds);
        if (asked) {
            std::vector<Choice> binding;
            for (Choice& c : choices)
                if (c.binds == asked) binding.push_back(std::move(c));
            choices = std::move(binding);
            if (binds) *binds = true;
        }
        // > 0: the object is bound better by `a`.
        const auto object_order = [&](const Choice& a, const Choice& b) {
            const auto of_volatile = [](const Choice& c) { return c.decl->ast_node->is_volatile_method; };
            return of_volatile(a) || of_volatile(b) ? b.object - a.object
                                                    : compare_object_bindings(a.bound, b.bound, object.is_rvalue);
        };
        auto better = [&](const Choice& a, const Choice& b) {
            if (const int order = object_order(a, b)) return order > 0;
            if (a.second.state == StandardSequence::State::Viable
                && b.second.state == StandardSequence::State::Viable) {
                if (const int order = compare_standard_sequences(a.second, b.second, st))
                    return order < 0;
            } else if (a.tail / 10 != b.tail / 10) {
                return a.tail / 10 < b.tail / 10;
            }
            if (a.decl->is_template != b.decl->is_template) return !a.decl->is_template;
            if (a.decl->is_template && a.decl->template_decl_node && b.decl->template_decl_node)
                return conversion_template_more_specialized(*a.decl->template_decl_node,
                    *b.decl->template_decl_node, st.target_info());
            return false;
        };
        Choice* chosen = nullptr;
        for (auto& candidate : choices) {
            bool best = true;
            for (const auto& other : choices)
                if (&candidate != &other && !better(candidate, other)) { best = false; break; }
            if (best) { chosen = &candidate; break; }
        }
        if (chosen) {
            const Declaration* winner = chosen->decl;
            const Scope* owner_scope = winner->owning_scope;
            const Declaration* owner = owner_scope ? owner_scope->owning_decl : nullptr;
            // `using B::operator int;` gives the function the access it stands in ([namespace.udecl]/19), and the
            // object converts to a base that is not accessible ([class.access.base]/5).
            const bool imported = owner && owner != from_cls && using_declaration_makes_public(*from_cls, *winner);
            if (winner->is_deleted || (!imported && (winner->access == Declaration::Access::Private
                || winner->access == Declaration::Access::Protected))) {
                if (refused) {
                    *refused = winner;
                    if (selected_result) *selected_result = std::move(chosen->result);
                }
                return false;
            }
            if (owner && owner != from_cls
                && !converts_to_base(from_cls, owner, st)
                && !(imported && concrete_base_relation(from_cls, owner, st) == BaseRelation::Inaccessible)) return false;
            if (selected_conversion) *selected_conversion = winner;
            if (second_standard_rank) *second_standard_rank = chosen->tail;
            if (selected_result) *selected_result = std::move(chosen->result);
            if (specialization_identity) *specialization_identity = std::move(chosen->specialization);
            return true;
        }
        if (tie)
            *tie = choices.size() > 1 && !unbound && std::all_of(choices.begin(), choices.end(), [&](const Choice& c) {
                return !c.decl->is_template && c.second.state == StandardSequence::State::Viable; });
        if (none) *none = choices.empty() && other_object && !unread && !to_cls;
        if (!choices.empty()) return false;
    }
    if (to_lvalue_ref) return false;
    if (to_cls && to_cls->kind == DeclKind::Type && to_cls->introduced_scope) {
        const Scope* to_scope = scope ? scope : to_cls->owning_scope;
        ProbeRefShape src;
        src.is_ref = src_lvalue;
        src.is_const = src_const;
        if (converting_ctor_accepts(*to_cls, from_type,
                                    st, to_scope, &src, ranking, selected_conversion, undecided, refused)) {
            if (second_standard_rank && selected_conversion && *selected_conversion)
                *second_standard_rank = kRankExact;
            return true;
        }
        // `S(long&&)` beside `S(const long&)`: that search knows no best one, the ranker of a call does.
        if (!ranking && !from_cls && !to_cls->is_template && !tree_has_dependent_name_ref(from_type)) {
            NodePtr source = deep_copy(from_type);
            if (src_const) source = add_cv_wrappers(std::move(source), kCvConst);
            if (src_lvalue) source = lvalue_reference_to(std::move(source));
            bool waits = false;
            const ConstructorChoice made = choose_constructor(to_type, *to_cls, class_constructor_candidates(*to_cls, &st),
                {source.get()}, st, to_scope, /*copy_init=*/true, &waits);
            if (!waits && made.result == ConstructorChoice::Result::Found && made.constructor) {
                if (selected_conversion) *selected_conversion = made.constructor;
                if (second_standard_rank) *second_standard_rank = kRankExact;
                return true;
            }
        }
    }
    return false;
}

bool closure_converts_to(const Node& from, const Node& written, const Declaration& cls, const Node& to, SymbolTable& st,
                         const Scope* scope, bool* waits) {
    // The conversion function is const, not volatile.
    if (!verdict_is_closure_class(&cls) || !closure_call_operator(cls)) return false;
    const auto behind_aliases = [&](const Node& n) {
        const Node* const a = alias_target_type(n, st, scope);
        return a ? deep_copy(*a) : nullptr;
    };
    const Node* object = peel_type_alias_chain(&written, st, scope, st.instance_registry());
    if (object && object->kind == NodeKind::ReferenceType && !object->children.empty()) object = object->children[0].get();
    if (value_category::is_cv_qualified_type(object, KeywordId::Volatile, behind_aliases)) return false;
    const Node* wanted = refbind::peel_ref_and_cv(&to);
    if (wanted) wanted = ast_helpers::peel_cv(peel_type_alias_chain(wanted, st, scope, st.instance_registry()));
    // The pointer converts to `bool` ([conv.bool]), which a generic closure deduces nothing from. (Narrowing in braces.)
    if (wanted && wanted->kind == NodeKind::BuiltinType && wanted->keyword_id == KeywordId::Bool)
        return !closure_call_operator(cls)->is_template && cls.ast_node
            && cls.ast_node->lambda_pointer_conversion == LambdaPointerConversion::Available;
    if (!wanted || wanted->kind != NodeKind::PointerType) return false;
    if (closure_call_operator(cls)->is_template) {
        // The body says what it returns once the operator is made, which that question asks for.
        bool guessed = false;
        if (!closure_function_pointer(from, cls, to, st, scope, &guessed)) return false;
        if (guessed) {
            if (waits) *waits = true;
            return false;
        }
    }
    return user_conversion_exists(from, &cls, to, nullptr, st, scope, /*src_lvalue=*/false, /*src_const=*/false,
                                  /*to_lvalue_ref=*/false, /*allow_explicit=*/false);
}

bool user_conversion_exists(const Node& from_type, const Declaration* from_cls, const Node& to_type,
                            const Declaration* to_cls, SymbolTable& st, const Scope* scope, bool src_lvalue,
                            bool src_const, bool to_lvalue_ref, bool allow_explicit,
                            const Declaration** selected_conversion, bool ranking, int* second_standard_rank,
                            NodePtr* selected_result, std::string* specialization_identity, bool* undecided) {
    return select_user_conversion(from_type, from_cls, to_type, to_cls, st, scope, src_lvalue, src_const, to_lvalue_ref,
                                  allow_explicit, selected_conversion, ranking, second_standard_rank, selected_result,
                                  specialization_identity, undecided, nullptr);
}

// #2215: a read-only lookup result query. Inference must not merge default
// arguments or use the resolver's pass-local redeclaration cache.
const Declaration* single_ordinary_function(
    const std::vector<const Declaration*>& candidates, const Node& use, const target::TargetInfo& ti) {
    if (candidates.empty()) return nullptr;
    const Scope* owner = nullptr;
    for (const Declaration* d : candidates) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node
            || d->is_template || d->template_decl_node || d->is_specialization
            || d->is_dependent || d->associated_constraints() || !d->owning_scope)
            return nullptr;
        // Member functions have additional object-parameter identity and
        // target-selection rules; this query owns ordinary free functions.
        if (d->owning_scope->kind != ScopeKind::Global
            && d->owning_scope->kind != ScopeKind::Namespace) return nullptr;
        if (owner && owner != d->owning_scope) return nullptr;
        owner = d->owning_scope;
    }
    const auto same_signature = [&ti](const Declaration* a, const Declaration* b) {
        if (a->name != b->name || a->is_noexcept != b->is_noexcept) return false;
        const Node* x = a->ast_node;
        const Node* y = b->ast_node;
        if ((x->kind != NodeKind::FuncDecl && x->kind != NodeKind::FuncDef)
            || (y->kind != NodeKind::FuncDecl && y->kind != NodeKind::FuncDef)
            || x->children.size() < 3 || y->children.size() < 3
            || !x->children[0] || !y->children[0]
            || !same_canonical_type(*x->children[0], *y->children[0], ti)) return false;
        const Node* px = x->children[2].get();
        const Node* py = y->children[2].get();
        if (!px || !py || px->kind != NodeKind::ParamList
            || py->kind != NodeKind::ParamList
            || px->children.size() != py->children.size()) return false;
        for (std::size_t i = 0; i < px->children.size(); ++i) {
            const Node* p = px->children[i].get();
            const Node* q = py->children[i].get();
            if (p && q && p->kind == NodeKind::VariadicEllipsis
                && q->kind == NodeKind::VariadicEllipsis) continue;
            if (!p || !q || p->kind != NodeKind::ParamDecl || p->is_pack || q->is_pack
                || q->kind != NodeKind::ParamDecl || p->children.empty()
                || q->children.empty() || !p->children[0] || !q->children[0]
                || !same_canonical_type(*p->children[0], *q->children[0], ti)) return false;
        }
        return true;
    };
    auto visible = candidates;
    drop_declarations_after(visible, use);
    if (visible.empty()) return nullptr;
    const Declaration* pick = visible.front();
    for (const Declaration* d : visible) {
        if (d != pick && !same_signature(pick, d)) return nullptr;
    }
    // A visible declaration makes its definition available even when that
    // definition comes later. The existing position filter's structural
    // signature rescue cannot recognize alias/plain type spellings; apply
    // the same proven identity used above, without exposing later overloads.
    for (const Declaration* d : candidates) {
        const Node* n = d->ast_node;
        if (n->kind == NodeKind::FuncDef && !n->children.empty()
            && n->children.back() && n->children.back()->kind == NodeKind::Block
            && same_signature(pick, d)) pick = d;
    }
    return pick;
}
