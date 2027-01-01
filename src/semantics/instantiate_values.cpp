// Instances of templates: value arguments — folding them to constants (`fold_nttp_slot_to_value`), the name
// of an instance (`synth_template_id`), the types of the arguments.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"

namespace instantiate_internal {
namespace {

// #1228 (slow path) — an UNNAMED defaulted template parameter's default
// is substituted HERE, during `instantiate_all`, so it is the ONE
// template argument in the program that the pipeline's
// `fold_variable_templates` and `fold_template_arg_constants` STEPs
// (compiler.cpp `run_pipeline`, both of which run BEFORE
// `instantiate_all`) never see. It therefore reached the key speller as
// a LIVE expression — `std::enable_if_t<!std::is_integral_v<float>>` —
// which the ONE engine has to decline, and the declined position used
// to be filled with the bare `<expr>` string: ONE key for every
// slow-path failure in the whole TU, so two unrelated templates shared
// one instance, one body and one `static`.
//
// Re-running exactly those passes, in the pipeline's own order —
// `fold_intrinsics`, `fold_variable_templates`,
// `fold_template_arg_constants` — over just this argument turns it
// into the VALUE it denotes (`enable_if_t<true>`, which the speller's
// CB-212 hook then reduces to `void`). This is not a second speller and
// not a second folder: it is the same three folds every other template
// argument already went through, applied to the one argument the pass
// order skipped. `fold_intrinsics` is in the list because the earlier
// STEPs already rewrote the PATTERN's `is_integral_v<T>` into the
// intrinsic call `__is_integral(T)`, so what substitution hands over is
// `!__is_integral(float)` — a shape only the intrinsic fold answers.
//
// The var-template maps must come from the WHOLE TU:
// `fold_variable_templates_in` over the live root reproduces the
// STEP's own collection (`fold_variable_templates` collects from the
// tree it rewrites, which there IS the root), and a source set holding
// only the templates the argument NAMES stops one hop short —
// `is_integral_v<float>` rewrites to `is_integral<float>::value` and
// needs `is_integral` in the same maps to reach `false`.
//
// Guarded by the CHEAP question first: an argument the engine already
// spells is returned untouched, so the synthesised TemplateId — which
// `substitute` also uses as the injected-class-name self-reference and
// which is stashed as `Instance::synth_args_tree` — stays bit-for-bit
// what it was for every request except the one that used to produce
// `<expr>`.
NodePtr fold_substituted_default(NodePtr arg, SymbolTable& st,
                                  const Node* tu_root) {
    if (!arg || !tu_root) return arg;
    std::string probe;
    if (spell_with_st(*arg, probe, st)) return arg;
    const std::vector<const Node*> sources{tu_root};
    // INSIDE the argument first. All three folds rewrite the CHILDREN
    // of their input, so calling them on the argument NODE leaves the
    // argument's own top-level shape alone and reaches everything under
    // it: `enable_if_t<!is_integral_v<float>>` keeps its alias head —
    // which the key speller's own CB-212 hook reduces (`enable_if_t<
    // true>` → `void`) — while `!is_integral_v<float>` inside it
    // becomes `true`. Handing the whole argument to the fold instead
    // would INLINE the alias into `enable_if<…>::type`, a
    // QualifiedName the engine cannot spell at all: the fold's job here
    // is the VALUE under the argument, not the argument's spelling.
    semantics::fold_intrinsics(*arg, st);
    semantics::fold_variable_templates_in(*arg, sources, &st);
    semantics::fold_template_arg_constants(*arg, st);
    if (spell_with_st(*arg, probe, st)) return arg;
    // Still nothing — the argument's own TOP-LEVEL node is what needs
    // replacing (a bare var-template reference standing as the whole
    // argument). Give it a parent slot; `TemplateArgList` is that
    // parent's real kind here, and it is the kind
    // `fold_template_arg_constants` folds a non-literal entry under.
    // Its result is kept only if it actually earned an identity: this
    // stage can also INLINE an alias-template head into
    // `enable_if<…>::type`, a QualifiedName that spells no better than
    // what it replaced.
    Node wrapper;
    wrapper.kind = NodeKind::TemplateArgList;
    wrapper.start_loc = arg->start_loc;
    wrapper.end_loc = arg->end_loc;
    wrapper.children.push_back(deep_copy(*arg));
    semantics::fold_intrinsics(wrapper, st);
    semantics::fold_variable_templates_in(wrapper, sources, &st);
    semantics::fold_template_arg_constants(wrapper, st);
    if (!wrapper.children.empty()
        && spell_with_st(*wrapper.children[0], probe, st)) {
        return std::move(wrapper.children[0]);
    }
    return arg;
}

// #2033 — the NON-TYPE template arguments of a freshly SUBSTITUTED
// instance body, folded to their VALUES by the same three folds
// `fold_substituted_default` above applies (`fold_intrinsics`,
// `fold_variable_templates_in` over the live TU root,
// `fold_template_arg_constants`).
//
// `S1<T, U> { using type = K<Br<T, U>::value>; }` hands `instantiate_all`
// the body `K<Br<int, int>::value>`: the pipeline's
// `fold_variable_templates` STEP, which turns the SAME argument written
// in `main` into its value (it inlines `Br`'s partial-specialisation
// initializer under the mapping, recursively, and reduces the type
// aliases the initializer names), ran before `instantiate_all` and
// never sees an instance body, and the body's own
// `fold_template_arg_constants` can only read an initializer through a
// pinned declaration — `Br<int, int>` does not exist yet, and when it
// does its initializer is itself a request (`Mx<Rk<int, int>::value,
// …>::value`). So the key kept the NAME: `K<Br<int, int>::value>` is a
// different instance from `K<5>` ([temp.type]/1 — the identity of a
// non-type argument is its value), and where the named member belongs
// to a class template the #1186 guard refuses it outright ("names a
// constant object instead of its value") — #2023's variant design,
// `__alt_bcount<__alt_brank<T, Ts...>::value, …>`.
//
// ONE-SIDED, and a VALUE change only: only an argument in a NON-TYPE
// parameter's position (read off the head's template parameter list),
// only a concrete one, only one the cheap folder cannot already
// answer, and the result is taken only when it IS a literal — a type
// argument is never touched and a partial fold is dropped, so the
// argument is either its value or exactly what it was.
const Node* template_param_list_of_head(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return nullptr;
    }
    const Declaration* d = tid.children[0]->resolved_decl;
    if (!d) return nullptr;
    const Node* td = d->template_decl_node;
    if (!td && d->ast_node && d->ast_node->kind == NodeKind::TemplateDecl) {
        td = d->ast_node;
    }
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    return td->children[0].get();
}

void structural_signature(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind));
    out += ':';
    out.append(n.text.data(), n.text.size());
    out += ':';
    out += std::to_string(n.int_value);
    out += '(';
    for (const auto& c : n.children) {
        if (c) structural_signature(*c, out);
        out += ',';
    }
    out += ')';
}

// #2033 round 2 — a PLACEHOLDER-typed non-type parameter (`auto V`,
// `decltype(auto) V`, `auto* P`): the argument's TYPE is deduced from
// the argument ([temp.param]/6, [temp.arg.nontype]/1) and is part of
// the instance's identity (`X<5L>` is not `X<5>`, [temp.type]/1). The
// fold below produces a BARE literal whose type is the folded
// expression's, not the argument's (`Br<T,T>::value` declared `long`
// folds to an `int` 5), so for such a parameter the slot is left as
// written — the pre-#2033 behaviour — instead of guessing a type. The
// one exception, a member read folded with its template-id so that the
// member's type is kept, is `placeholder_slot_wants_member_value`.
bool nttp_param_type_is_placeholder(const Node& t) {
    if ((t.kind == NodeKind::BuiltinType && t.keyword_id == KeywordId::Auto)
        || t.kind == NodeKind::ConstrainedAutoType) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && nttp_param_type_is_placeholder(*c)) return true;
    }
    return false;
}

// #3175 — a bare name of a class-scope static member of an instance
// (`num` in `using type = ratio<num, den>;` inside `ratio<2, 4>`,
// re-pinned to that instance's own member): a constant of THAT
// instance, the C-4 shape.
bool names_per_instance_static_member(const Node& a) {
    if (a.kind != NodeKind::NameRef) return false;
    const Declaration* d = a.resolved_decl;
    if (!d || d->kind != DeclKind::Variable) return false;
    const Scope* home = d->owning_scope;
    if (!home || !scope_pred::is_class(home)) return false;
    return scope_inside_template(home)
        || (home->owning_decl && home->owning_decl->is_specialization);
}

bool nttp_arg_needs_value_fold(const Node& a, const target::TargetInfo& ti) {
    // A qualified ENUMERATOR (`E::One`) already IS a value — the one
    // `nttp_value` reads for the pick — though the key's folder keeps a
    // namespace-scope one as written (#1040) and so answers null below.
    // Read as "wants evaluation", it made every pick it took part in
    // undecided (#2172), and the member-alias chase refused its answer:
    // `is_c<pe<E::One, const int>::type>` matched no `is_c<const T>`.
    if (a.kind == NodeKind::QualifiedName) {
        const Declaration* d = a.resolved_decl;
        if (!d && !a.children.empty() && a.children.back()) {
            d = a.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Enumerator) return false;
    }
    // So is an ADDRESS constant (`&gobj`, `&f`): no fold makes it a
    // literal, and the pick compares it as written.
    if (a.kind == NodeKind::UnaryOp && a.punct_id == PunctuatorId::Amp
        && a.children.size() == 1 && a.children[0]) {
        const Node& o = *a.children[0];
        const Declaration* d = o.resolved_decl;
        if (!d && o.kind == NodeKind::QualifiedName && !o.children.empty()
            && o.children.back()) {
            d = o.children.back()->resolved_decl;
        }
        if (d && (d->kind == DeclKind::Variable
                  || d->kind == DeclKind::Function)) {
            return false;
        }
    }
    switch (a.kind) {
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
        case NodeKind::BinaryOp:
        case NodeKind::UnaryOp:
        case NodeKind::TernaryExpr:
        case NodeKind::ParenExpr:
        case NodeKind::CallExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::RequiresExpr:
        case NodeKind::NoexceptExpr:
            break;
        default:
            return false;
    }
    if (!args_are_concrete(a) || semantics::is_enumeration_value(a, ti)) return false;
    return semantics::fold_template_arg(a, ti) == nullptr;
}

// `size` of `static constexpr int size = TS<T>::value;` in an instance, whose
// initializer the folds by name do not read (a partial specialization of `TS` gives
// the value): written as `(int)TS<X<2>>::value`, which they fold as any argument.
bool spell_out_member_constants(NodePtr& n) {
    if (!n || n->kind == NodeKind::TemplateArgList || n->kind == NodeKind::SizeofExpr || n->kind == NodeKind::DecltypeExpr
        || n->kind == NodeKind::NoexceptExpr || n->kind == NodeKind::LambdaExpr || n->kind == NodeKind::RequiresExpr
        || (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Amp)) return false;
    if (!names_per_instance_static_member(*n)) {
        bool any = false;
        for (auto& c : n->children) any = spell_out_member_constants(c) || any;
        return any;
    }
    const Declaration& d = *n->resolved_decl;
    const Node* const var = d.ast_node;
    if (!d.member_specializations.empty() || !var || var->kind != NodeKind::VarDecl || var->children.size() != 3
        || !var->children[0] || !var->children[2]) return false;
    const Node* type = var->children[0].get();
    if (!d.is_constexpr && !(type->kind == NodeKind::QualifiedType && type->keyword_id == KeywordId::Const)) return false;
    for (int hop = 0; type && hop < 64; ++hop) {
        type = ast_helpers::peel_cv(type);
        const Node* const next = value_category::alias_hop_through_pin(type);
        if (!next) break;
        type = next;
    }
    const Node* init = var->children[2].get();
    if (init->kind == NodeKind::InitList && init->children.size() == 1) init = init->children[0].get();
    if (!type || type->kind != NodeKind::BuiltinType || !init || init->kind == NodeKind::InitList
        || tree_has_dependent_name_ref(*init)) return false;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = n->start_loc;
    cast->end_loc = n->end_loc;
    cast->children.push_back(deep_copy(*type));
    cast->children.push_back(deep_copy(*init));
    n = std::move(cast);
    return true;
}

// Are the types in the template arguments of `n` known? The value of `Kind<It>::value` with an alias `It` of
// a member of a class that is not instantiated yet can be that of the primary template, wrongly.
bool template_args_are_known(const Node& n, SymbolTable& st) {
    return n.kind == NodeKind::TemplateArgList ? !holds_type_not_known_yet(n, st)
        : std::all_of(n.children.begin(), n.children.end(),
                      [&](const NodePtr& c) { return !c || template_args_are_known(*c, st); });
}

}  // namespace

// Does `a` name a constant or an enumerator of a class that is an instance, `Cond<take, …>` with `static constexpr bool
// take = !rest::template has<H>();`? Its `rest`, and with it the value, may be known in a later round only.
bool names_constant_of_an_instance(const Node& a) {
    const Node* name = &a;
    while (name->kind == NodeKind::ParenExpr && name->children.size() == 1 && name->children[0]) name = name->children[0].get();
    const Declaration* const d = name->kind == NodeKind::NameRef ? name->resolved_decl : nullptr;
    const Scope* const in = d ? d->owning_scope : nullptr;
    if (!in || in->kind != ScopeKind::Class || !in->owning_decl || !in->owning_decl->is_specialization || !d->ast_node) return false;
    const Node& made = *d->ast_node;
    if (d->kind == DeclKind::Enumerator) return made.kind == NodeKind::Enumerator && made.children.size() > 1;
    if (d->kind != DeclKind::Variable || made.kind != NodeKind::VarDecl || made.children.size() < 3 || !made.children[0]) return false;
    const Node& type = *made.children[0];
    const Node* const core = ast_helpers::peel_cv(&type);
    return (d->is_constexpr || (type.kind == NodeKind::QualifiedType && type.keyword_id == KeywordId::Const))
        && core && core->kind == NodeKind::BuiltinType;
}

// One argument slot `a` that `nttp_arg_wants_evaluation` has already
// accepted, folded to its VALUE: replaced only when the folds produce a
// literal, so the slot is either its value or exactly what it was.
// Returns true when it was replaced.
bool fold_nttp_slot_to_value(NodePtr& a, SymbolTable& st,
                             const Node* tu_root) {
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::TemplateArgList;
    wrapper.start_loc = a->start_loc;
    wrapper.end_loc = a->end_loc;
    wrapper.children.push_back(deep_copy(*a));
    // The pipeline interleaves the two folds (`fold_intrinsics`,
    // `fold_variable_templates`, `fold_intrinsics`, …, and the
    // post-instantiate pair): an intrinsic the var-template fold
    // exposes (`is_same_v<int, double>` → `__is_same(int, double)`)
    // is a value only after the NEXT intrinsic fold, and the alias
    // it guards (`conditional_t<…>`) is inlined only by the fold
    // after that. Same order here, to a fixpoint — the structural
    // signature stops changing — not a fixed count.
    std::string before;
    int spelled_out = 0;
    for (;;) {
        semantics::fold_intrinsics(wrapper, st);
        semantics::fold_variable_templates_in(wrapper, sources, &st);
        semantics::fold_template_arg_constants(wrapper, st);
        if (wrapper.children.size() != 1 || !wrapper.children[0]
            || semantics::is_template_arg_literal(*wrapper.children[0])) {
            break;
        }
        std::string after;
        structural_signature(*wrapper.children[0], after);
        if (after == before && (spelled_out++ == 16 || !spell_out_member_constants(wrapper.children[0]))) break;
        before = std::move(after);
    }
    if (wrapper.children.size() != 1 || !wrapper.children[0]) return false;
    // A value of an enumeration has no literal: it is the enumerator, or a cast. A requirement without a
    // verdict keeps its template-id, so the value of one is taken with an unknown type, too.
    const Node& value = *wrapper.children[0];
    if (!semantics::is_template_arg_literal(value)
        && (!holds_template_id(*a) || holds_template_id(value)
            || !semantics::nttp_value(value, st.target_info())
            || !(asks_a_requirement(*a) || template_args_are_known(*a, st))))
        return false;
    a = std::move(wrapper.children[0]);
    return true;
}

namespace {

// #2862 — the one PLACEHOLDER-slot argument the note above no longer
// has to leave as written: `Cls<args>::member` for a `template<auto V>`
// parameter. `fold_variable_templates` types that read by the MEMBER's
// declared type when it knows the slot is deduced
// (`keep_member_value_type`), so the written `AV<L<int>::s>` with
// `static constexpr short s = 3;` is `AV<(short)3>`. The same argument
// substituted into an instance body (`AV<L<T>::s>` in `f<int>`) must
// name that same instance; left as written it was filed as a second
// one, `AV<L<int>::s>`, and the lowering fold then bound the call to
// a third, `AV<(int)3>`. Only an id-expression whose identity is its
// typed value (`nttp_identity_of_argument`: not a `decltype(auto)`
// glvalue), never an operand expression, whose fold would type the
// result by the promoted operation instead.
bool placeholder_slot_wants_member_value(const Node& arg, const Node& params,
                                         std::size_t index,
                                         const target::TargetInfo& ti) {
    if (arg.kind != NodeKind::QualifiedName
        || params.kind != NodeKind::TemplateParamList
        || params.children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params.children.size() - 1);
    const Node* p = params.children[pi].get();
    if (!p || p->kind != NodeKind::TemplateNonTypeParam
        || p->children.empty() || !p->children[0]) {
        return false;
    }
    if (index >= params.children.size() && !p->is_pack) return false;
    if (!nttp_param_type_is_placeholder(*p->children[0])) return false;
    if (semantics::nttp_param_binds_object(params, index)) return false;
    if (semantics::nttp_identity_of_argument(*p, arg)
        != semantics::NttpIdentity::TypedValue) {
        return false;
    }
    return nttp_arg_needs_value_fold(arg, ti);
}

// Slot `index` of `tid` folded to its value WITH its template-id, so
// the fold binds it to its parameter exactly as it does in the written
// tree (`fold_nttp_slot_to_value` folds an argument alone, where the
// parameter is unknown). Replaced only by a literal. Returns true when
// it was replaced.
bool fold_placeholder_slot_to_value(Node& tid, std::size_t index,
                                    SymbolTable& st, const Node* tu_root) {
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::Block;   // a neutral context: no argument nesting
    wrapper.start_loc = tid.start_loc;
    wrapper.end_loc = tid.end_loc;
    wrapper.children.push_back(deep_copy(tid));
    const std::size_t arity = tid.children[1]->children.size();
    auto slot = [&]() -> NodePtr* {
        Node* t = wrapper.children.size() == 1 ? wrapper.children[0].get()
                                               : nullptr;
        if (!t || t->kind != NodeKind::TemplateId || t->children.size() < 2
            || !t->children[1]
            || t->children[1]->kind != NodeKind::TemplateArgList
            || t->children[1]->children.size() != arity) {
            return nullptr;
        }
        return &t->children[1]->children[index];
    };
    std::string before;
    for (;;) {
        semantics::fold_intrinsics(wrapper, st);
        semantics::fold_variable_templates_in(wrapper, sources, &st);
        semantics::fold_template_arg_constants(wrapper, st);
        NodePtr* s = slot();
        if (!s || !*s || semantics::is_template_arg_literal(**s)) break;
        std::string after;
        structural_signature(**s, after);
        if (after == before) break;
        before = std::move(after);
    }
    NodePtr* s = slot();
    if (!s || !*s || !semantics::is_template_arg_literal(**s)) return false;
    tid.children[1]->children[index] = std::move(*s);
    return true;
}

// Does the template-id name `__make_integer_seq<…>`, through alias templates
// (`make_index_sequence<N>`)?
bool names_integer_seq(const Node& tid) {
    const Node* t = &tid;
    for (int hops = 0; hops < 8 && t && t->kind == NodeKind::TemplateId && !t->children.empty() && t->children[0]; ++hops) {
        const Node& head = *t->children[0];
        const Node& leaf = head.kind == NodeKind::QualifiedName && !head.children.empty() ? *head.children.back() : head;
        if (leaf.text == "__make_integer_seq") return true;
        const Declaration* d = head.resolved_decl ? head.resolved_decl : leaf.resolved_decl;
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::UsingAliasDecl
            || d->ast_node->children.size() < 2) return false;
        t = d->ast_node->children[1].get();
    }
    return false;
}

}  // namespace

// `make_index_sequence<3>`, whose argument the substitution supplied, is the
// `integer_sequence<size_t, 0, 1, 2>` it is where it was written so: the
// pipeline's folds, which expand it there, never see an instance body.
void expand_integer_seq(NodePtr& slot, SymbolTable& st, const Node* tu_root) {
    if (slot->kind != NodeKind::TemplateId || !names_integer_seq(*slot) || !args_are_concrete(*slot)) return;
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::Block;
    wrapper.start_loc = slot->start_loc;
    wrapper.end_loc = slot->end_loc;
    wrapper.children.push_back(deep_copy(*slot));
    // The length is the last argument of each of the names.
    const auto fold_length = [&] {
        Node* const tid = wrapper.children.size() == 1 ? wrapper.children[0].get() : nullptr;
        if (!tid || tid->kind != NodeKind::TemplateId || tid->children.size() < 2 || !names_integer_seq(*tid)) return;
        auto& args = tid->children[1]->children;
        if (!args.empty() && args.back() && nttp_arg_needs_value_fold(*args.back(), st.target_info()))
            (void)fold_nttp_slot_to_value(args.back(), st, tu_root);
        // `tuple_size_v<T>` is the cast `size_t(3)`.
        if (const auto length = !args.empty() && args.back() && args.back()->kind == NodeKind::CastExpr
                ? semantics::nttp_value(*args.back(), st.target_info()) : std::nullopt) {
            auto literal = std::make_unique<Node>();
            literal->kind = NodeKind::IntegerLit;
            literal->int_value = *length;
            literal->start_loc = args.back()->start_loc;
            literal->end_loc = args.back()->end_loc;
            args.back() = std::move(literal);
        }
    };
    fold_length();
    semantics::fold_variable_templates_in(wrapper, sources, &st);
    fold_length();
    semantics::fold_intrinsics(wrapper, st);
    if (wrapper.children.size() == 1 && wrapper.children[0]
        && wrapper.children[0]->kind == NodeKind::TemplateId && !names_integer_seq(*wrapper.children[0]))
        slot = std::move(wrapper.children[0]);
}

void fold_nttp_args_in_instance_body(Node& n, SymbolTable& st,
                                     const Node* tu_root, const Scope* scope) {
    if (const Scope* const own = st.scope_for(&n)) scope = own;
    const semantics::ArgumentsWrittenIn here(scope);
    for (auto& c : n.children) {
        if (!c) continue;
        fold_nttp_args_in_instance_body(*c, st, tu_root, scope);
        expand_integer_seq(c, st, tu_root);
    }
    // #3167 — an array BOUND is a value too ([dcl.array]/1): `X<int[K<T>
    // ::n]>` substituted to `X<int[K<int>::n]>` is `X<int[2]>`. The
    // member read is folded by the same folds as a non-type slot (the
    // pipeline's `fold_variable_templates` never sees an instance body),
    // then reduced to the bare literal every bound is
    // (`fold_concept_id_args`), before the enclosing template-id is
    // read. Post-order: an inner bound first.
    if (n.kind == NodeKind::ArrayType && n.children.size() >= 2
        && n.children[1]
        && nttp_arg_needs_value_fold(*n.children[1], st.target_info())
        && fold_nttp_slot_to_value(n.children[1], st, tu_root)) {
        semantics::fold_concept_id_args(n, st);
    }
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return;
    }
    const Node* params = template_param_list_of_head(n);
    if (!params || params->children.empty()) return;
    Node& args = *n.children[1];
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a) continue;
        // #2862 — a deduced slot's member read, typed by the member.
        if (placeholder_slot_wants_member_value(*a, *params, i,
                                                st.target_info())) {
            (void)fold_placeholder_slot_to_value(n, i, st, tu_root);
            continue;
        }
        // #2171 — the one slot / argument test (instantiate.h).
        if (!nttp_arg_wants_evaluation(*a, *params, i, st.target_info())) continue;
        (void)fold_nttp_slot_to_value(a, st, tu_root);
    }
}

// `static constexpr decltype(g()) size = K;` in an instance: the value of such a
// constant is asked by its type, so a builtin one is written out.
void name_decltypes_of_constant_members(Node& n, SymbolTable& st, const Scope* scope) {
    if (const Scope* const own = st.scope_for(&n)) scope = own;
    for (auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::ClassBody || c->kind == NodeKind::ClassDecl || c->kind == NodeKind::DeclModifierList)
            name_decltypes_of_constant_members(*c, st, scope);
        if (c->kind != NodeKind::VarDecl || c->children.size() < 3 || !c->children[0]) continue;
        // `static constexpr bool value = decltype(test<T>(0))::value;`: a member of the class that names.
        if (Node* const init = c->children[2].get(); init && init->kind == NodeKind::QualifiedName
            && !init->children.empty() && init->children[0] && init->children[0]->kind == NodeKind::DecltypeExpr
            && !tree_has_dependent_name_ref(*init->children[0])) {
            NodePtr of = infer_decltype_type(*init->children[0], st, scope, st.instance_registry());
            if (of && of->kind == NodeKind::TemplateId && args_are_concrete(*of)) init->children[0] = std::move(of);
        }
        NodePtr* type = &c->children[0];
        while (*type && (*type)->kind == NodeKind::QualifiedType && !(*type)->children.empty()) type = &(*type)->children[0];
        if (!*type || (*type)->kind != NodeKind::DecltypeExpr || tree_has_dependent_name_ref(**type)) continue;
        NodePtr named = infer_decltype_type(**type, st, scope, st.instance_registry());
        if (named && named->kind == NodeKind::BuiltinType) *type = std::move(named);
    }
}

// `g` or `A::num / g` with a static member `g` of the instance.
bool reads_per_instance_static_member(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::LambdaExpr) return false;
    return names_per_instance_static_member(n)
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && reads_per_instance_static_member(*c); });
}

// #3175 — every non-type argument slot of `n` that names this
// instance's own static member (`names_per_instance_static_member`,
// read AFTER the instance's names are re-pinned to its declarations),
// folded to its value: `ratio<num, den>` in `ratio<2, 4>` is
// `ratio<1, 2>`. Before, `fold_template_arg_constants` left a member
// whose initialiser calls a constexpr function with arguments as its
// name, and the key `ratio<std::num, std::den>` was ONE instance for
// every ratio. Only a value parameter: a placeholder's type and a
// reference's object are not this question.
void fold_per_instance_member_args(Node& n, SymbolTable& st,
                                   const Node* tu_root) {
    for (auto& c : n.children) {
        if (!c) continue;
        fold_per_instance_member_args(*c, st, tu_root);
        expand_integer_seq(c, st, tu_root);   // its length may name the instance's own `c::size`
    }
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return;
    }
    const Node* params = nullptr;
    Node& args = *n.children[1];
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || !reads_per_instance_static_member(*a)) continue;
        if (!params) params = template_param_list_of_head(n);
        if (!params || params->children.empty()) return;
        const std::size_t pi = std::min(i, params->children.size() - 1);
        const Node* p = params->children[pi].get();
        if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
        if (i >= params->children.size() && !p->is_pack) continue;
        if (!p->children.empty() && p->children[0]
            && nttp_param_type_is_placeholder(*p->children[0])) {
            continue;
        }
        if (semantics::nttp_param_binds_object(*params, i)) continue;
        // Such a member's initialiser is a constant expression that may
        // CALL a constexpr function (`… / std::__ratio_gcd(N, D)`): its
        // value is asked as #3167 asks an array bound's, with the call's
        // parameters bound to its arguments.
        (void)fold_nttp_slot_to_value(a, st, tu_root);
    }
}

namespace {

// The values inside the type `n`, `In<sizeof(Bx<long>)>` or `int[sizeof(C)]`, folded likewise.
bool fold_values_in_type(Node& n, SymbolTable& st, const Node* tu_root) {
    bool changed = false;
    const Node* const params = template_param_list_of_head(n);
    for (auto& c : n.children) {
        if (!c) continue;
        if (n.kind == NodeKind::ArrayType && &c != &n.children[0]) {
            if (c->kind != NodeKind::IntegerLit) changed = fold_nttp_slot_to_value(c, st, tu_root) || changed;
            continue;
        }
        if (!params || c->kind != NodeKind::TemplateArgList) {
            changed = fold_values_in_type(*c, st, tu_root) || changed;
            continue;
        }
        for (std::size_t i = 0; i < c->children.size(); ++i) {
            NodePtr& a = c->children[i];
            if (!a) continue;
            const bool value = nttp_arg_wants_evaluation(*a, *params, i, st.target_info());
            changed = (value ? fold_nttp_slot_to_value(a, st, tu_root) : fold_values_in_type(*a, st, tu_root)) || changed;
        }
    }
    return changed;
}

}  // namespace

bool fold_default_filled_nttp_args(const Node& template_decl,
                                   const Node& tid, SymbolTable& st,
                                   const Node* tu_root,
                                   std::vector<NodePtr>& replaced) {
    if (!tu_root || template_decl.children.empty()
        || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node& params = *template_decl.children[0];
    Node& args = const_cast<Node&>(*tid.children[1]);
    // Never while ANOTHER argument of the request is itself unreduced
    // (no identity, or an unresolved name — `const __underlying_type(
    // Color)`, which substitution does not reduce under a cv-qualifier):
    // the default reads that argument (`tr<S>::v`), and folding it now
    // would pick `tr`'s primary and freeze a WRONG literal into the
    // use site. Left as an expression the request is refused exactly as
    // before, and a later visit — after the argument is reduced — can
    // still fold it.
    for (const auto& a : args.children) {
        if (!a || template_arg_is_default_filled(*a)) continue;
        if (arg_has_no_identity(*a, st.target_info())
            || !args_are_concrete_at(*a, /*unresolved_is_concrete=*/false)) {
            return false;
        }
    }
    bool changed = false;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || !template_arg_is_default_filled(*a)) continue;
        const bool member_of_auto = placeholder_slot_wants_member_value(*a, params, i, st.target_info());
        const Node* const param = params.children[std::min(i, params.children.size() - 1)].get();
        const bool type = param && param->kind == NodeKind::TemplateTypeParam;
        if (!member_of_auto && !type && !nttp_arg_wants_evaluation(*a, params, i, st.target_info())) {
            continue;
        }
        const NodeKey old_key{a.get()};
        const bool in_set = is_default_filled(*a);
        NodePtr value;
        if (member_of_auto) {
            // `template<class T, auto N = A<T>::v>`: typed by the member.
            const NodePtr whole = deep_copy(tid);
            if (!fold_placeholder_slot_to_value(*whole, i, st, tu_root)) continue;
            value = std::move(whole->children[1]->children[i]);
        } else {
            // `D<B>` with a local `using B = decltype(y);` and `bool C = is_integral_v<remove_cv_t<U>>`: the value is the one for the type of `B`.
            if (names_type_without_answer(*a, st)) continue;
            value = deep_copy(*a);
            name_types_of_local_aliases(value, st);
            if (!(type ? fold_values_in_type(*value, st, tu_root) : fold_nttp_slot_to_value(value, st, tu_root))) continue;
        }
        a->live_ticket_.edited();
        replaced.push_back(std::move(a));
        a = std::move(value);
        a->is_default_filled_arg = true;
        if (in_set) {
            default_filled_tids().erase(old_key);
            default_filled_tids().insert(NodeKey{a.get()});
        }
        changed = true;
    }
    return changed;
}

// `K<sizeof(Hold<long>) == 16>`, `K<tr<Hold<long>>::value>`: the written
// non-type arguments that name a class whose layout was unknown when the
// folds of the whole tree ran. What a value replaces goes to `replaced`: a
// queued request may name a template-id inside it.
void fold_nttp_args_reading_sizes(const Node& template_decl, const Node& tid,
                                  SymbolTable& st, const Node* tu_root,
                                  std::vector<NodePtr>& replaced) {
    if (!tu_root || template_decl.children.empty() || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.children.size() < 2 || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) return;
    Node& args = const_cast<Node&>(*tid.children[1]);
    const semantics::ArgumentsWrittenIn somewhere(nullptr);
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || template_arg_is_default_filled(*a)) continue;
        NodePtr value;
        if (nttp_arg_wants_evaluation(*a, *template_decl.children[0], i, st.target_info())) {
            value = deep_copy(*a);
            if (!fold_nttp_slot_to_value(value, st, tu_root)) continue;
        } else if (a->kind == NodeKind::QualifiedName || a->kind == NodeKind::TemplateId) {
            // `sum<sum<R>::type>` is `sum<ratio<2>>`: the member of an instance that is not filed under that
            // name yet is not found by any later use.
            value = semantics::member_type_with_values(*a, st);
        }
        if (!value) continue;
        std::swap(a, value);
        replaced.push_back(std::move(value));
    }
}

// `tu_root` — the live TU root, for #1228's `fold_substituted_default`
// (the only unnamed-default argument it touches is one the engine
// cannot spell). Null keeps the pre-#1228 behaviour: no fold.
NodePtr synth_template_id(const Node& template_decl,
                           const SubstitutionMap& mapping,
                           SymbolTable& st,
                           const SubstitutionPackMap& pack_mapping,
                           const Node* tu_root) {
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return nullptr;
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
        // Ctor template: name slot is children[0] (the class name).
        // CB-72 — member-template-ctor instantiation via
        // `instantiate_on_demand`.
        if (!wrapped.children.empty()
            && wrapped.children[0]->kind == NodeKind::NameRef) {
            tmpl_name_node = wrapped.children[0].get();
        }
    }
    if (!tmpl_name_node) return nullptr;

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = template_decl.start_loc;
    tid->end_loc = template_decl.end_loc;

    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    if (tmpl_name_node->kind == NodeKind::OperatorName) {
        // OperatorName has no text — synthesise the canonical
        // `operator<…>` spelling so the instance's canonical name
        // (and the instance dump) is readable.
        head->text = st.intern(spell_operator_name(*tmpl_name_node));
    } else {
        head->text = tmpl_name_node->text;
    }
    head->start_loc = tmpl_name_node->start_loc;
    head->end_loc = tmpl_name_node->end_loc;
    // Pin the head NameRef's `resolved_decl` to the primary template
    // Declaration. Downstream consumers — ADL's `collect_from_type`,
    // `operand_is_class_typed`'s lookup, alias_target_scope's instance
    // walk — read the head's `resolved_decl` to recover the owning
    // namespace. Without this pin, a synth'd TemplateId carrying just
    // a bare text-only NameRef ("duration") looked unresolvable from
    // the call site (main has no visible "duration"), so ADL returned
    // 0 associated namespaces for arguments whose deduced type wraps
    // back into the same template's class-instance (e.g. `auto mn =
    // chrono::seconds::min()` deduces to `duration<long long int,
    // ratio<1, 1>>`, then `mn >= mx` couldn't find the chrono
    // `operator>=`). CB-110.
    if (Declaration* primary =
            st.primary_for_template_decl(&template_decl)) {
        head->resolved_decl = primary;
    }
    tid->children.push_back(std::move(head));

    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = template_decl.start_loc;
    args->end_loc = template_decl.end_loc;

    // Emit args in TemplateParamList order so canonical spelling is
    // stable across runs. For pack template params, the pack's
    // elements expand inline as separate args. For UNNAMED params
    // (`template<class A, class = void>` — the second has no
    // NameRef child, only the default-type), fall back to the
    // param's default-type expression directly: there's nothing
    // in `mapping` to look up, but the canonical spelling still
    // needs the position filled.
    const Node& params = *template_decl.children[0];
    std::size_t param_index = 0;
    for (const auto& p : params.children) {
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
        // CB-183 — Unnamed primary param: recover the bound arg
        // via the synthetic `__cpplet_unnamed_t_<idx>` key seeded
        // by build_mapping. Mirrors spell_canonical's fallback so
        // the slow path also produces the right TemplateArgList.
        if (!name_node && (unnamed_written || !unnamed_default)) {
            ++param_index;
            if (!unnamed_written) continue;
            args->children.push_back(deep_copy(*unnamed_written));
            continue;
        }
        ++param_index;
        if (p->is_pack && name_node) {
            auto pit = pack_mapping.find(name_node->text);
            if (pit == pack_mapping.end()) continue;  // empty pack
            for (const Node* elem : pit->second) {
                args->children.push_back(deep_copy(*elem));
            }
            continue;
        }
        if (name_node) {
            auto it = mapping.find(name_node->text);
            if (it == mapping.end()) return nullptr;
            args->children.push_back(deep_copy(*it->second));
        } else {
            // Substitute through the mapping in case the unnamed
            // param's default references earlier named params — and
            // through the PACK mapping: a function template's default
            // may follow its pack and read it ([temp.param]/14 allows
            // a parameter after a function template's pack when it is
            // deducible or defaulted). With an empty pack map
            // `template <class... A, class = enable_if_t<(sizeof...(A)
            // > 0)>>` kept a live `sizeof...(A)` in the key, the
            // request had no identity, and the call / brace init lost
            // its only candidate.
            // w118 r4 (#2136), #2706 — a function template's or a
            // constructor template's unnamed default
            // takes the ONE substituted-default rule its NAMED twin
            // takes in `deduce_template_args` (deduce.h
            // `substitute_template_param_default`): `class =
            // decltype(dv<T&>()++)` gets its calls bound at the
            // definition and is answered there, instead of reaching
            // the scope-less key speller unbound (no identity — the
            // call left unresolved).
            NodePtr sub_tree;
            if (tmpl_name_node && (wrapped.kind == NodeKind::FuncDef
                                   || wrapped.kind == NodeKind::FuncDecl
                                   || wrapped.kind == NodeKind::CtorDef
                                   || wrapped.kind == NodeKind::CtorDecl)) {
                sub_tree = substitute_template_param_default(
                    *unnamed_default, template_decl, mapping, pack_mapping,
                    st);
            } else {
                SubstitutionResult sub =
                    substitute(*unnamed_default, mapping, pack_mapping, st.target_info());
                if (sub.ok) sub_tree = std::move(sub.tree);
            }
            if (!sub_tree) return nullptr;
            // #1228 — the two folds `run_pipeline` ran before
            // `instantiate_all`, applied to the one argument that pass
            // order skipped. Without this the key speller sees a live
            // `!std::is_integral_v<float>` and has to decline.
            NodePtr folded = fold_substituted_default(std::move(sub_tree),
                                                       st, tu_root);
            if (!folded) return nullptr;
            args->children.push_back(std::move(folded));
        }
    }
    tid->children.push_back(std::move(args));
    return tid;
}

}  // namespace instantiate_internal

// #2171 — see instantiate.h.
bool nttp_arg_wants_evaluation(const Node& arg, const Node& params,
                               std::size_t index, const target::TargetInfo& ti) {
    if (params.kind != NodeKind::TemplateParamList
        || params.children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params.children.size() - 1);
    const Node* p = params.children[pi].get();
    if (!p || p->kind != NodeKind::TemplateNonTypeParam) return false;
    // Past the last parameter only a trailing PACK absorbs it.
    if (index >= params.children.size() && !p->is_pack) return false;
    if (!p->children.empty() && p->children[0]
        && nttp_param_type_is_placeholder(*p->children[0])) {
        return false;
    }
    // #2698 — a reference parameter's argument names an object.
    if (semantics::nttp_param_binds_object(params, index)) return false;
    return nttp_arg_needs_value_fold(arg, ti);
}

bool array_bound_wants_evaluation(const Node& type, const target::TargetInfo& ti) {
    return type.kind == NodeKind::ArrayType && type.children.size() >= 2 && type.children[1]
        && !semantics::is_template_arg_literal(*type.children[1])
        && !tree_has_dependent_name_ref(*type.children[1])
        && nttp_arg_needs_value_fold(*type.children[1], ti);
}

bool auto_argument_wants_evaluation(const Node& arg, const Node& params, std::size_t index, const target::TargetInfo& ti) {
    return placeholder_slot_wants_member_value(arg, params, index, ti);
}

// See instantiate.h.
bool fold_member_for_auto_parameter(Node& tid, std::size_t index, SymbolTable& st) {
    const InstanceRegistry* registry = st.instance_registry();
    const Node* tu_root = registry ? registry->root_ast() : nullptr;
    const Node* params = tu_root ? template_param_list_of_head(tid) : nullptr;
    if (!params || tid.children.size() < 2 || index >= tid.children[1]->children.size()
        || !tid.children[1]->children[index]
        || semantics::nttp_arg_evaluation_suppressed()
        || !placeholder_slot_wants_member_value(*tid.children[1]->children[index], *params, index,
                                                st.target_info())) return false;
    semantics::NttpArgEvaluationReentryGuard no_reentry;
    return fold_placeholder_slot_to_value(tid, index, st, tu_root);
}

// #2874 — see instantiate.h.
NodePtr fold_deduced_nttp_default(const Node& value, const Node& params,
                                  std::size_t index,
                                  const SubstitutionMap& bound,
                                  SymbolTable& st) {
    const InstanceRegistry* registry = st.instance_registry();
    const Node* tu_root = registry ? registry->root_ast() : nullptr;
    if (!tu_root
        || !nttp_arg_wants_evaluation(value, params, index,
                                      st.target_info())) {
        return nullptr;
    }
    // G1's guard (`fold_default_filled_nttp_args`): never next to an
    // argument that is itself unreduced — the default reads it, and the
    // fold would freeze a value read from a primary trait.
    for (const auto& [name, v] : bound) {
        if (!v) continue;
        if (arg_has_no_identity(*v, st.target_info())
            || !args_are_concrete_at(*v, /*unresolved_is_concrete=*/false)) {
            return nullptr;
        }
    }
    NodePtr slot = deep_copy(value);
    semantics::bind_constants_of_plain_classes(*slot, st);   // `(int)T::value`
    if (!fold_nttp_slot_to_value(slot, st, tu_root)) return nullptr;
    return slot;
}

namespace instantiate_internal {
namespace {

// w11-r2 — [temp.arg.nontype]/2: the value a non-type parameter stands
// for in a substituted BODY is a converted constant expression of the
// PARAMETER's type. An integer-literal argument is filed as written
// (`S<2147483647>` for `template<long N>`) and a literal is typed by its
// suffix and value, so without this the body's `N + 1` read an `int`
// and wrapped — in the folder and in the IR alike. Rebinds every
// non-type parameter of `param_lists` (first list wins on a name) whose
// argument is an IntegerLit to a copy stamped with the parameter's type
// (fold_constants.cpp `stamp_literal_as_type`), owned by `storage`; an
// argument of any other folding shape (w11-r3: CharLit, BoolLit,
// enumerator, constexpr name) is folded first, for an int-or-wider
// parameter (`fold_nttp_argument_as_type`). A
// parameter typed by an earlier type parameter (`template<class T, T
// v>`) reads that parameter's argument from the same mapping. BODY
// mappings only: the key speller reads a literal's value, never its
// suffix, and every caller spells its key before calling this.
// w11-r4: the elements of a non-type template PACK (`template<long...
// Ns>`) live in `packs`, not in `mapping`; each element is folded and
// stamped exactly as a scalar argument is (the element type is the pack
// parameter's declared type, `T` of `template<class T, T... vs>` read
// from `mapping`), so `(Ns + ... + 0xFFFFFFFFu)` over a `unsigned long`
// pack does not wrap at 32 bits.
// [temp.arg.nontype]/2 with [conv.func] and [conv.array]: `f` and `a` given
// for a pointer (`int (*V)(int)`, `int* V`, `auto V`) are the values `&f` and
// `&a[0]`, so `decltype(V)` is a pointer type and `sizeof(V)` its size.
// Given for a reference they are the objects themselves, and `decltype(V)`
// is a reference type: `(x)`. No node for any other argument or parameter.
NodePtr stamp_designating_argument(const Node& arg, const Node& type) {
    const auto declaration = [](const Node& n) -> const Declaration* {
        const Node* leaf = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children.back().get() : &n;
        if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) leaf = leaf->children[0].get();
        return leaf && leaf->resolved_decl ? leaf->resolved_decl : n.resolved_decl;
    };
    const Node* const name = ast_helpers::peel_parens(&arg);
    const auto designated = [&](const Node* t) {
        for (int hop = 0; t && hop < 64; ++hop) {
            t = ast_helpers::peel_cv(t);
            const Declaration* const d = t ? declaration(*t) : nullptr;
            const Node* const target = d && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (!target) break;
            t = target;
        }
        return t;
    };
    const Node* const to = designated(&type);
    if (!to || !name) return nullptr;
    const auto wrap = [&](NodeKind kind, NodePtr inner) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = arg.start_loc;
        n->end_loc = arg.end_loc;
        n->children.push_back(std::move(inner));
        return n;
    };
    // `nullptr` for `int* V` is the null pointer of that type ([conv.ptr]/1, [conv.mem]/1).
    if (name->kind == NodeKind::NullPtrLit
        && (to->kind == NodeKind::PointerType || to->kind == NodeKind::MemberPointerType)) {
        auto null = wrap(NodeKind::NamedCast, deep_copy(type));
        null->keyword_id = KeywordId::StaticCast;
        null->children.push_back(deep_copy(*name));
        return null;
    }
    if (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName
        && name->kind != NodeKind::TemplateId) return nullptr;
    const Declaration* const of = declaration(*name);
    if (!of || (of->kind != DeclKind::Function && (of->kind != DeclKind::Variable || of->is_template))) return nullptr;
    // `f`, a template, for `int (*V)(int)`: the function of that type ([over.over]/1).
    if (of->is_template && name->kind != NodeKind::TemplateId) {
        if (to->kind != NodeKind::PointerType || tree_has_dependent_name_ref(type)) return nullptr;
        auto selected = wrap(NodeKind::NamedCast, deep_copy(type));
        selected->keyword_id = KeywordId::StaticCast;
        selected->children.push_back(deep_copy(*name));
        return selected;
    }
    if (to->kind == NodeKind::ReferenceType) {
        const auto* const same_name = of->kind == DeclKind::Function && of->owning_scope
            ? of->owning_scope->find_direct(of->name) : nullptr;
        if (!same_name || same_name->size() < 2) return wrap(NodeKind::ParenExpr, deep_copy(*name));
        // `P(1)` calls the function that was chosen: `(*&f)(1)`, for `f(1)` would choose again.
        NodePtr address = wrap(NodeKind::UnaryOp, deep_copy(*name));
        address->punct_id = PunctuatorId::Amp;
        NodePtr function = wrap(NodeKind::UnaryOp, std::move(address));
        function->punct_id = PunctuatorId::Star;
        return wrap(NodeKind::ParenExpr, std::move(function));
    }
    const bool placeholder = (to->kind == NodeKind::BuiltinType && to->keyword_id == KeywordId::Auto)
        || to->kind == NodeKind::ConstrainedAutoType;
    if (!placeholder && to->kind != NodeKind::PointerType && to->kind != NodeKind::FunctionType) return nullptr;
    NodePtr object = deep_copy(*name);
    if (of->kind == DeclKind::Variable) {
        const Node* const declared = of->ast_node && of->ast_node->kind == NodeKind::VarDecl
            ? designated(ast_helpers::child_at(*of->ast_node, 0)) : nullptr;
        if (!declared || declared->kind != NodeKind::ArrayType) return nullptr;
        object = wrap(NodeKind::SubscriptExpr, std::move(object));
        auto zero = std::make_unique<Node>();
        zero->kind = NodeKind::IntegerLit;
        zero->text = "0";
        zero->start_loc = arg.start_loc;
        zero->end_loc = arg.end_loc;
        object->children.push_back(std::move(zero));
    }
    NodePtr address = wrap(NodeKind::UnaryOp, std::move(object));
    address->punct_id = PunctuatorId::Amp;
    return address;
}

NodePtr stamp_one_nttp_argument(const Node& arg, const Node& type, const target::TargetInfo& ti) {
    if (NodePtr designating = stamp_designating_argument(arg, type)) return designating;
    if (type.kind == NodeKind::MemberPointerType
        && arg.kind == NodeKind::UnaryOp && arg.punct_id == PunctuatorId::Amp) {
        // The NTTP's declared type selects an overloaded member address.
        // Keep that target in the substituted body through the ordinary
        // static-cast path, just as numeric arguments keep their type.
        auto cast = std::make_unique<Node>();
        cast->kind = NodeKind::NamedCast;
        cast->keyword_id = KeywordId::StaticCast;
        cast->start_loc = arg.start_loc;
        cast->end_loc = arg.end_loc;
        cast->children.push_back(deep_copy(type));
        cast->children.push_back(deep_copy(arg));
        return cast;
    }
    // #2605 — a floating argument is a value of the parameter's floating
    // type; a placeholder parameter's (`auto`, `C auto`, `decltype(auto)`
    // of a prvalue or of an unparenthesized name) is a value of its own.
    // The body reads that value, never the constant object it was named by.
    if (semantics::is_floating_nttp_type(type, ti))
        return semantics::fold_floating_constant_as(arg, type, ti);
    const bool placeholder =
        (type.kind == NodeKind::BuiltinType && type.keyword_id == KeywordId::Auto)
        || type.kind == NodeKind::ConstrainedAutoType;
    const bool decltype_auto = type.kind == NodeKind::DecltypeExpr && !type.children.empty()
        && type.children[0] && type.children[0]->kind == NodeKind::BuiltinType
        && type.children[0]->keyword_id == KeywordId::Auto;
    if ((placeholder || (decltype_auto && arg.kind != NodeKind::ParenExpr))
        && arg.kind != NodeKind::FloatLit) {
        if (NodePtr f = semantics::fold_floating_constant(arg, ti)) return f;
        // `decltype(V)` is the type of the value, `char` for a `const char` object.
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName)
            if (NodePtr value = semantics::fold_template_arg(arg, ti)) return value;
    }
    if (arg.kind == NodeKind::IntegerLit) {
        NodePtr lit = deep_copy(arg);
        // `IC<bool, 1>`, `IC<char, 65>`: the body reads `true` and `'A'`.
        const auto kind = semantics::integral_type_kind(type);
        if (kind == target::IntKind::Bool && (arg.int_value == 0 || arg.int_value == 1)) {
            lit->kind = NodeKind::BoolLit;
            lit->keyword_id = arg.int_value ? KeywordId::True : KeywordId::False;
            lit->type_modifiers = 0;
            return lit;
        }
        if (kind == target::IntKind::Char && arg.int_value >= -128 && arg.int_value <= 255) {
            static const std::string bytes = [] {
                std::string all;
                for (int c = 0; c < 256; ++c) all += static_cast<char>(c);
                return all;
            }();
            lit->kind = NodeKind::CharLit;
            lit->keyword_id = KeywordId::Char;
            lit->type_modifiers = 0;
            lit->text = std::string_view(bytes).substr(
                static_cast<unsigned char>(arg.int_value), 1);
            return lit;
        }
        if (!semantics::stamp_literal_as_type(*lit, type, ti)) return nullptr;
        return lit;
    }
    // w11-r3: a CharLit / BoolLit / enumerator / constexpr argument
    // folds to its value first, then is stamped.
    if (NodePtr value = semantics::fold_nttp_argument_as_type(arg, type, ti)) return value;
    // `constexpr E v = E::a;` for `template <E x>`: the enumerator.
    if ((arg.kind != NodeKind::NameRef && arg.kind != NodeKind::QualifiedName)
        || (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName)
        || !semantics::enumeration_type_decl_named(type)) return nullptr;
    return semantics::fold_template_arg(arg, ti);
}

}  // namespace
}  // namespace instantiate_internal

void stamp_nttp_arguments(const std::vector<const Node*>& param_lists,
                          SubstitutionMap& mapping,
                          std::vector<NodePtr>& storage,
                          const target::TargetInfo& ti,
                          SubstitutionPackMap* packs) {
    std::unordered_set<std::string_view> seen;
    for (const Node* params : param_lists) {
        if (!params || params->kind != NodeKind::TemplateParamList) continue;
        for (const auto& tp : params->children) {
            if (!tp || tp->kind != NodeKind::TemplateNonTypeParam
                || tp->children.size() < 2 || !tp->children[0]
                || !tp->children[1]
                || tp->children[1]->kind != NodeKind::NameRef) {
                continue;
            }
            const std::string_view nm = tp->children[1]->text;
            if (!seen.insert(nm).second) continue;
            const Node* type = ast_helpers::peel_cv(tp->children[0].get());
            if (type && type->kind == NodeKind::NameRef) {
                auto tit = mapping.find(type->text);
                if (tit != mapping.end() && tit->second) {
                    type = tit->second;
                } else if (packs && packs->count(type->text)) {
                    // `template<class... Ts, Ts... vs>`: a per-element
                    // type; not rebound here.
                    continue;
                }
            }
            if (!type) continue;
            NodePtr concrete_type;
            if (type->kind == NodeKind::MemberPointerType || type->kind == NodeKind::PointerType) {
                SubstitutionResult sub = substitute(*type, mapping, ti);
                if (sub.ok && sub.tree) {
                    concrete_type = std::move(sub.tree);
                    type = concrete_type.get();
                }
            }
            auto it = mapping.find(nm);
            if (it != mapping.end() && it->second) {
                NodePtr lit = stamp_one_nttp_argument(*it->second, *type, ti);
                if (!lit) continue;
                storage.push_back(std::move(lit));
                it->second = storage.back().get();
                continue;
            }
            if (!packs || !tp->is_pack) continue;
            auto pit = packs->find(nm);
            if (pit == packs->end()) continue;
            for (const Node*& elem : pit->second) {
                if (!elem) continue;
                NodePtr lit = stamp_one_nttp_argument(*elem, *type, ti);
                if (!lit) continue;
                storage.push_back(std::move(lit));
                elem = storage.back().get();
            }
        }
    }
}
