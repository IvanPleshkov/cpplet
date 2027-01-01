// Types of expressions and deduction: the type of a name — a variable declared `auto`, a capture, an enumerator, a
// specialization of a variable template, and the const of a copy.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {

// Extract a NameRef's owning declaration, used by infer_type when the
// expression is a variable / parameter / field reference.
const Declaration* lookup_name_decl(const Node& name_ref,
                                     SymbolTable& st,
                                     const Scope* scope) {
    if (name_ref.kind != NodeKind::NameRef) return nullptr;
    // The object `v<int>` of a variable template: no lookup from here finds a
    // name spelled so, `n::v<int>` lost its qualifier with the fold.
    if (name_ref.resolved_decl && name_ref.resolved_decl->kind == DeclKind::Variable
        && !name_ref.text.empty() && name_ref.text.back() == '>') return name_ref.resolved_decl;
    LookupRequest req;
    req.path = {name_ref.text};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    req.tu = name_ref.tu_index;
    // `[&] { return noexcept(x.m()); }`: the lambda has no capture of `x`.
    req.unevaluated_operand = t_unevaluated_operand != nullptr;
    apply_global_qualifier(st, name_ref, req);
    // #2612 — [basic.scope.pdecl]/1: the TYPE of `x` in `int r = x;
    // long x = 2;` is the outer `x`'s, not the later local's. The same
    // point-of-declaration predicate the resolver's phase-1 pin asks
    // (lookup.h `lookup_declared_before`), so the binding and the type
    // inferred for it agree; an unstamped node (tu_order 0) is plain
    // `lookup`.
    LookupResult res = lookup_declared_before(st, req, name_ref.tu_order);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (!name_ref.is_elaborated_type) discard_hidden_tags(res);
    if (res.candidates.size() != 1)
        return single_ordinary_function(res.candidates, name_ref, st.target_info());
    return res.candidates.front();
}

// For a Declaration that's a Variable / Parameter / Field, the AST
// shape is one of:
//   VarDecl(Type, Name, …)
//   ParamDecl(Type, Name)
//   FieldDecl(Type, Name) — not yet a distinct kind, falls into VarDecl
// The type slot is children[0] of the decl's ast_node.
const Node* type_slot_of(const Declaration& d) {
    // Synthesised type takes precedence — used by structured-binding
    // names that don't have a VarDecl-shaped ast_node.
    if (d.synthesized_type) return d.synthesized_type.get();
    if (!d.ast_node) return nullptr;
    const Node& n = *d.ast_node;
    // A BIT-FIELD has its declared type too ([class.bit]/1, [expr.ref]:
    // `s.x` of `unsigned x : 3` is an `unsigned int` lvalue) — its WIDTH
    // only matters to the promotion (`promote_bit_field_operand`).
    if (n.kind == NodeKind::VarDecl
        || n.kind == NodeKind::ParamDecl
        || n.kind == NodeKind::FieldDecl
        || n.kind == NodeKind::BitFieldDecl
        // A non-type template parameter has a declared type even while
        // its value is dependent. auto x = N can deduce that type now.
        || n.kind == NodeKind::TemplateNonTypeParam) {
        if (!n.children.empty()) return n.children[0].get();
    }
    return nullptr;
}

namespace {

// A type slot that is still the bare `auto` placeholder — no
// wrapper chain. Deliberately narrower than resolve_auto.cpp's
// `contains_auto_anchor`: the wrapper variants (`auto&`, `const
// auto`, `auto*`) need that pass's splice/peel rules, so we leave
// them alone here.
bool is_bare_auto_slot(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// #1453 — true when a type tree spells the `auto` placeholder
// ANYWHERE inside it, wrappers and template arguments alike. Such a
// tree is a NON-ANSWER, never a type: it means some entity the
// inference read has not been deduced on this hop. `infer_type` must
// not bake one into a COMPOSITE it synthesises (`initializer_list<E>`
// below), because the composite is no longer an `auto` anchor and
// resolve_auto.cpp's #577 refusal — which walks the anchor chain
// only — can never see the placeholder again.
bool type_spells_auto_placeholder(const Node& t) {
    if (is_bare_auto_slot(t)) return true;
    for (const auto& c : t.children) {
        if (c && type_spells_auto_placeholder(*c)) return true;
    }
    return false;
}

}  // namespace
}  // namespace deduce_internal

bool type_contains_auto_anchor(const Node& t) {
    if (is_bare_auto_slot(t)) return true;
    if (t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
        && t.children[0] && is_bare_auto_slot(*t.children[0])) {
        return true;
    }
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (!t.children.empty() && t.children[0]) {
            return type_contains_auto_anchor(*t.children[0]);
        }
    }
    return false;
}

bool type_awaits_arguments(const Node& type, SymbolTable& st, const Scope* scope, int depth) {
    const bool name = type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedName;
    // `using V = Bx<V>;` in a class names the `V` outside, which the lookup from here does not find.
    const Node* const named = name && depth < 16
        ? peel_type_alias_chain(&type, st, scope, st.instance_registry()) : nullptr;
    const Node& t = named ? *named : type;
    if (t.kind == NodeKind::DecltypeExpr || t.keyword_id == KeywordId::Auto) return true;
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
        // A part of `n::C<X>` is no name of this scope.
        return c && !(t.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef)
            && type_awaits_arguments(*c, st, scope, depth + 1);
    });
}

bool names_undeduced_variable(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Node* const type = n.resolved_decl && n.resolved_decl->kind == DeclKind::Variable
            ? type_slot_of(*n.resolved_decl) : nullptr;
        return type && type_contains_auto_anchor(*type);
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_undeduced_variable(*c); });
}

namespace deduce_internal {

bool type_mentions_dependent(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && type_mentions_dependent(*c)) return true;
    }
    return false;
}

// A type that is still the bare NAME of a class template — no argument
// list — under any reference / cv wrapper: `std::pair` read off the
// prvalue `std::pair{40, 2.0}` before `apply_ctad` has rewritten the
// callee into `std::pair<int, double>` ([dcl.type.class.deduct]/1 —
// a placeholder for a deduced class type, not a type). Not an answer
// yet: a caller that adopted it would fix a variable's type as the
// template name and never see the CTAD result (#2678 r5). Declared in
// deduce.h (#2760: the trait fold asks it of a `decltype` operand's
// declared type), so defined outside the anonymous namespace.

}  // namespace deduce_internal

bool type_is_pending_ctad_name(const Node& t) {
    const Node* p = &t;
    while (p && (p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)) {
        if (p->children.empty()) return false;
        p = p->children[0].get();
    }
    if (!p || (p->kind != NodeKind::NameRef
               && p->kind != NodeKind::QualifiedName)) {
        return false;
    }
    const Declaration* d = p->resolved_decl;
    if ((!d || !d->is_template) && p->kind == NodeKind::QualifiedName
        && !p->children.empty() && p->children.back()) {
        if (const Declaration* leaf = p->children.back()->resolved_decl)
            d = leaf;
    }
    return d && d->kind == DeclKind::Type && d->is_template
           && d->template_decl_node && d->ast_node
           && d->ast_node->kind == NodeKind::ClassDecl;
}

const Declaration* decltype_named_variable(const Node& decltype_expr) {
    const Node* op = decltype_expr.children.size() == 1
        ? decltype_expr.children[0].get() : nullptr;
    while (op && op->kind == NodeKind::ParenExpr && op->children.size() == 1)
        op = op->children[0].get();
    if (!op || (op->kind != NodeKind::NameRef && op->kind != NodeKind::QualifiedName))
        return nullptr;
    const Declaration* d = op->resolved_decl;
    if (!d && op->kind == NodeKind::QualifiedName && !op->children.empty()
        && op->children.back()) d = op->children.back()->resolved_decl;
    return d && d->kind == DeclKind::Variable && d->ast_node
            && d->ast_node->kind == NodeKind::VarDecl
            && !d->ast_node->children.empty() && d->ast_node->children[0]
        ? d : nullptr;
}

namespace deduce_internal {
namespace {

// The reference-wrapper spelling of a still-unresolved `auto` slot:
// `auto&`, `auto&&`, `const auto&` — a Reference/Qualified wrapper
// chain that bottoms out in bare `auto` and contains at least one
// reference. Pointer wrappers (`auto*`) are excluded: their deduction
// peels a layer off the initializer instead of the wrapper supplying
// it, and nothing here needs that case.
bool is_ref_wrapped_auto_slot(const Node& n) {
    const Node* p = &n;
    bool saw_ref = false;
    while (p && (p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)) {
        saw_ref = saw_ref || p->kind == NodeKind::ReferenceType;
        if (p->children.empty() || !p->children[0]) return false;
        p = p->children[0].get();
    }
    return saw_ref && p && is_bare_auto_slot(*p);
}

// The cv-only spelling of a still-unresolved `auto` slot: `const
// auto`, `volatile auto`, `const volatile auto` — a QualifiedType chain
// bottoming out in bare `auto`, no reference, no pointer.
bool is_cv_wrapped_auto_slot(const Node& n) {
    const Node* p = &n;
    bool saw_cv = false;
    while (p && p->kind == NodeKind::QualifiedType) {
        saw_cv = true;
        if (p->children.empty() || !p->children[0]) return false;
        p = p->children[0].get();
    }
    return saw_cv && p && is_bare_auto_slot(*p);
}

// Replace the bare-`auto` anchor inside a COPY of a wrapper chain
// with `inferred`, keeping the user-written reference / cv shape.
// Mirrors resolve_auto.cpp's `splice_auto_anchor`, minus the pointer
// leg (see above).
bool splice_auto_anchor_copy(Node& t, NodePtr inferred) {
    if (t.children.empty() || !t.children[0]) return false;
    if (is_bare_auto_slot(*t.children[0])) {
        t.children[0] = std::move(inferred);
        return true;
    }
    if (t.children[0]->kind == NodeKind::ReferenceType
        || t.children[0]->kind == NodeKind::QualifiedType) {
        return splice_auto_anchor_copy(*t.children[0], std::move(inferred));
    }
    return false;
}

}  // namespace

// An `x` in `type` that is looked up: not the member of `p.x` or `N::x`.
static const Node* name_in_type(const Node& type, std::string_view name) {
    if (type.kind == NodeKind::NameRef) return type.text == name ? &type : nullptr;
    const bool member = type.kind == NodeKind::MemberAccess || type.kind == NodeKind::QualifiedName;
    for (const auto& c : type.children) {
        if (const Node* const found = c ? name_in_type(*c, name) : nullptr) return found;
        if (member) break;
    }
    return nullptr;
}

// The type of a name the capture list of a lambda in the tree declares: the
// captured variable's, or what `[v = e]` deduces from `e`, both read where the
// lambda is written. Null for another declaration and when not known yet.
// Asked under a `ReadThroughCaptures` only: in the tree of an instance the body
// of a lambda is still to be copied into its closure, whose member answers there.
thread_local int t_read_through_captures = 0;
// The declared type of `d`, `decltype(v)` or `const decltype(v)*`, as the type it denotes.
void name_types_of_decltypes(NodePtr& type, const Declaration& d, SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry) {
    const Scope* from = d.owning_scope ? d.owning_scope : scope;
    // A variable is not in scope in its own type: the `c` of `decltype(c)`, bound to
    // the `C` of `begin(C& c)`, is the caller's.
    if (const Node* const other = from ? name_in_type(*type, d.name) : nullptr; other && other->resolved_decl != &d)
        from = other->resolved_decl ? nullptr : from->parent;
    if (NodePtr denoted = answer_operand_decltype_leaf(*type, st, from, registry))
        type = std::move(denoted);
}

NodePtr captured_name_type(const Declaration& d, SymbolTable& st, const InstanceRegistry* registry) {
    const Node* cap = d.ast_node;
    if (!t_read_through_captures || !cap || cap->kind != NodeKind::Capture || cap->punct_id == PunctuatorId::Ellipsis
        || cap->keyword_id == KeywordId::This || cap->children.empty() || cap->children.size() > 2
        || !d.owning_scope || !d.owning_scope->parent) return nullptr;
    Scope* const outside = d.owning_scope->parent;
    static thread_local int depth = 0;
    if (depth >= 16) return nullptr;
    ++depth;
    NodePtr t;
    if (cap->children.size() == 2 && cap->children[1]) {
        t = infer_type(*cap->children[1], st, outside, registry);
        if (t && !cap->is_pack) {
            t = decay_auto_inference(std::move(t));
        } else if (t && t->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = PunctuatorId::Amp;
            ref->start_loc = t->start_loc;
            ref->end_loc = t->end_loc;
            ref->children.push_back(std::move(t));
            t = std::move(ref);
        }
    } else if (cap->children.size() == 1) {
        LookupRequest req;
        req.path = {d.name};
        req.from_scope = outside;
        req.kind = LookupKind::Ordinary;
        const LookupResult res = lookup_visible_at(st, req, cap->tu_order);
        if (!res.is_ambiguous && res.candidates.size() == 1
            && res.candidates.front()->kind == DeclKind::Variable) {
            Node name;
            name.kind = NodeKind::NameRef;
            name.text = d.name;
            name.tu_order = cap->tu_order;
            name.resolved_decl = res.candidates.front();
            t = infer_type(name, st, res.candidates.front()->owning_scope, registry);
        }
    }
    // The copy in a closure whose call operator is const.
    const Node* const lambda = d.owning_scope->ast_node;
    if (t && !cap->is_pack && lambda && lambda->kind == NodeKind::LambdaExpr
        && lambda_call_operator_is_const(*lambda)) {
        if (t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0])
            hoist_child(t, 0);
        add_object_cv(t, true, false);
    }
    --depth;
    if (t && (type_contains_auto_anchor(*t) || type_mentions_dependent(*t))) return nullptr;
    return t;
}

namespace {

// `auto v = init;` referenced BEFORE `resolve_auto_types` has run:
// the declaration's type slot is still the placeholder, so naive
// inference answers `auto`. `apply_ctad` sits earlier in
// run_pipeline than every resolve-auto hop, so a class-typed or
// lambda-typed `auto` variable used as a CTAD argument deduced
// `W<auto>` and the instance never materialised (#667 — the
// `overloaded{l1, l2}` idiom). Deduce through the initializer with
// the same rule resolve_auto will apply later, so the two agree.
//
// Returns null (caller falls back to the raw `auto` slot) when the
// declaration isn't a bare-`auto` variable with an initializer, or
// when the initializer's type still mentions a dependent name —
// writing a pre-substitution guess into a deduction is exactly the
// #268 failure mode.
//
// The `auto&` / `const auto&` / `auto&&` spellings go the same way,
// with resolve_auto's reference rule instead of the decay one (see
// the second half of the body) — that variant is the one that hides
// an ARRAY, because the wrapper suppresses the array-to-pointer
// decay and the referent type stays `T[N]` (#1063).
NodePtr read_auto_from_init(const Declaration& d, SymbolTable& st, const Scope* scope);

struct AutoTypes {
    struct Answer {
        NodePtr type;                      // null: not asked for since its initializer was resolved, or none yet
        std::size_t none_with = 0;         // "none yet" was the answer with so many instances
        bool waits = false, guesses = false;
        int cut_at = 0;                    // cut short by `kMaxAutoChain`, asked at this depth (from 1)
    };
    int users = 0;
    std::unordered_map<std::uint64_t, Answer> known;
    // The answers of one question (`DecltypeAnswersKept`), where nobody keeps the others: each link of `auto a = f<decltype(b)>(1);
    // auto c = f<decltype(a)>(1);` asks several times for the one before.
    std::unordered_map<std::uint64_t, Answer> of_question;
    unsigned long question = 0;
    std::size_t instances = 0;
};
thread_local AutoTypes t_auto_types;
// A type read from the initializer of a variable, whose type is read from the initializer of a variable, and so on.
constexpr int kMaxAutoChain = 8;
thread_local int t_auto_chain = 0;
thread_local long t_auto_chains_cut = 0;
void cut_auto_chain() {
    note_cut_evaluation();
    ++t_auto_chains_cut;
}

}  // namespace

NodePtr infer_through_auto_init(const Declaration& d, SymbolTable& st, const Scope* scope) {
    const auto kept = [&] { return d.ast_node ? t_auto_types.known.find(d.ast_node->serial) : t_auto_types.known.end(); };
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    if (const auto it = kept(); it != t_auto_types.known.end()) {
        if (it->second.type) return deep_copy(*it->second.type);
        // Every operand of the function asks again: `auto last = ranges::end(base_);` was read 36000 times.
        if (it->second.none_with && it->second.none_with == instances()) {
            if (it->second.waits) note_class_request_waited_for();
            if (it->second.guesses) note_undecided_alias_pick();
            return nullptr;
        }
    }
    const unsigned long question = DecltypeAnswersKept::question();
    if (t_auto_types.question != question || t_auto_types.instances != instances()) {
        // (`clear()` would write all the buckets that a large question has left. cpplet does not parse `decltype(m)().swap(m);`.)
        if (!t_auto_types.of_question.empty()) std::unordered_map<std::uint64_t, AutoTypes::Answer>().swap(t_auto_types.of_question);
        t_auto_types.question = question;
        t_auto_types.instances = instances();
    }
    if (const auto it = question && d.ast_node ? t_auto_types.of_question.find(d.ast_node->serial) : t_auto_types.of_question.end();
        it != t_auto_types.of_question.end() && (!it->second.cut_at || t_auto_chain + 1 >= it->second.cut_at)) {   // (Nearer, it sees more.)
        if (it->second.cut_at) cut_auto_chain();
        if (it->second.waits) note_class_request_waited_for();
        if (it->second.guesses) note_undecided_alias_pick();
        return it->second.type ? deep_copy(*it->second.type) : nullptr;
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count(), chains_cut = t_auto_chains_cut;
    const std::size_t before = instances();
    NodePtr type = read_auto_from_init(d, st, scope);
    if (question && d.ast_node && cut_evaluation_count() - cuts == t_auto_chains_cut - chains_cut && before == instances()
        && question == DecltypeAnswersKept::question())
        t_auto_types.of_question[d.ast_node->serial] = {type ? deep_copy(*type) : nullptr, before, waits != class_requests_waited_for(),
                                                        guesses != undecided_alias_pick_count(),
                                                        chains_cut != t_auto_chains_cut ? t_auto_chain + 1 : 0};
    if (const auto it = kept(); it != t_auto_types.known.end()) {
        if (type) it->second.type = deep_copy(*type);
        else if (cuts == cut_evaluation_count() && before == instances())
            it->second = {nullptr, before, waits != class_requests_waited_for(), guesses != undecided_alias_pick_count()};
    }
    return type;
}

namespace {

NodePtr read_auto_from_init(const Declaration& d, SymbolTable& st, const Scope* scope) {
    const Node* slot = type_slot_of(d);
    if (!slot) return nullptr;
    const bool bare = is_bare_auto_slot(*slot);
    // #1063 — `rewrite_array_range_fors` runs in the PRE segment and
    // asks `infer_type` "is the range an array?". With the slot still
    // spelled `auto&` the answer was "no", so the loop kept the
    // `__range.begin()` member-call form and lowered to a Placeholder.
    const bool ref_auto = !bare && is_ref_wrapped_auto_slot(*slot);
    // #2679 — `const auto e = init;` (a tuple-like structured binding's
    // hidden variable declared `const auto [a, b]`): by-value deduction
    // under a cv wrapper, the same decay as bare `auto`, then the
    // written cv on top.
    const bool cv_auto = !bare && !ref_auto && is_cv_wrapped_auto_slot(*slot);
    if (!bare && !ref_auto && !cv_auto) return nullptr;
    const Node* vd = d.ast_node;
    if (!vd || vd->kind != NodeKind::VarDecl) return nullptr;
    if (vd->children.size() < 3 || !vd->children[2]) return nullptr;
    // `auto x = x;` is ill-formed, but a malformed tree could still
    // hand us a cycle; cap the chain depth rather than recursing on
    // the native stack.
    if (t_auto_chain >= kMaxAutoChain) {
        cut_auto_chain();
        return nullptr;
    }
    ++t_auto_chain;
    // The member for `[v = e]` is declared in the closure, `e` is written
    // outside of it, where a name may be a capture of the lambda around.
    const bool of_closure = d.owning_scope && d.owning_scope->kind == ScopeKind::Class
        && d.owning_scope->lambda_enclosing;
    const Scope* init_scope = of_closure ? d.owning_scope->lambda_enclosing
        : d.owning_scope ? d.owning_scope : scope;
    std::optional<ReadThroughCaptures> around;
    if (of_closure) around.emplace();
    NodePtr inferred = infer_type(*vd->children[2], st, init_scope, st.instance_registry());
    // #2586 — the member-access cv, as resolve_auto.cpp's
    // `resolve_var_decl` adds it: `auto& c = t;` in a const member
    // function deduces `const M&`, here as later.
    inferred = qualify_member_expression_type(
        std::move(inferred), *vd->children[2],
        DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
    --t_auto_chain;
    if (!inferred) return nullptr;
    if (type_mentions_dependent(*inferred)) return nullptr;
    // #2678 r5 — CTAD has not run on the initializer yet (`auto p =
    // std::pair{40, 2.0};` read before `apply_ctad`): the inferred
    // type is the class template's bare name. Answer "not yet" in
    // every arm, so the caller keeps the raw `auto` slot and asks
    // again once the callee carries its deduced arguments.
    if (type_is_pending_ctad_name(*inferred)) return nullptr;
    if (bare || cv_auto) {
        inferred = decay_auto_inference(std::move(inferred));
        if (!inferred || is_bare_auto_slot(*inferred)) return nullptr;
        if (bare) return inferred;
        if (type_contains_auto_anchor(*inferred)) return nullptr;
        NodePtr out = deep_copy(*slot);
        if (!out || !splice_auto_anchor_copy(*out, std::move(inferred)))
            return nullptr;
        return out;
    }
    // Reference wrapper: per [dcl.spec.auto.deduct] the wrapper
    // supplies the binding, so the deduced `T` is the referent with
    // its cv intact — strip exactly one top-level reference and
    // splice, the same two steps resolve_auto.cpp's
    // `wrapper_chain_has_reference` leg takes.
    if (type_contains_auto_anchor(*inferred)) return nullptr;
    // #3134 — a reference placeholder binds a string literal's array
    // lvalue, not the decayed pointer `infer_type` reports.
    if (NodePtr lit = string_literal_lvalue_type(*vd->children[2]))
        inferred = std::move(lit);
    // #1529 (round 2) — a reference through an alias is a reference.
    inferred = expose_reference_alias(std::move(inferred), st, init_scope,
                                      st.instance_registry());
    // #2740 — `auto&& r = <lvalue>;` deduces `auto = A&` and reads `A&`,
    // the rule `resolve_var_decl` applies later (same predicate).
    const bool fwd_lvalue = forwarding_auto_deduces_lvalue_ref(
        *slot, inferred.get(), *vd->children[2],
        DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
    if (!fwd_lvalue) {   // d15 — `auto&& x = mki();` is `int&&`
        inferred = forwarding_auto_prvalue_type(
            *slot, std::move(inferred), *vd->children[2],
            DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
        if (!inferred) return nullptr;
    }
    if (inferred->kind == NodeKind::ReferenceType
        && inferred->children.size() == 1) {
        hoist_child(inferred, 0);
    }
    if (!inferred) return nullptr;
    inferred = strip_reference_pattern_cv(*slot, std::move(inferred), st,
                                          init_scope, st.instance_registry());
    NodePtr out = deep_copy(*slot);
    if (!out || !splice_auto_anchor_copy(*out, std::move(inferred))) {
        return nullptr;
    }
    if (fwd_lvalue) out->punct_id = PunctuatorId::Amp;
    return out;
}

}  // namespace

// Synthesise the EnumDecl name as a NameRef for enumerators, so
// `E::A` (or unscoped `A`) deduces template parameters as `E`. The
// enum class scope's `ast_node` points back at the EnumDecl; its
// first NameRef child carries the enum's spelling. Returned node is
// stored on the Declaration itself (`synthesized_type`) so the
// caller can rely on its lifetime. CB-60.
const Node* type_slot_of_enumerator(Declaration& d) {
    if (d.kind != DeclKind::Enumerator) return nullptr;
    if (d.synthesized_type) return d.synthesized_type.get();
    // Scope-builder stamps the declaring EnumDecl on the Declaration,
    // which is the only reliable source for an *unscoped* enum: its
    // enumerators land in the enclosing scope, and that scope may be
    // the global one (no `ast_node`) or a class one (members hang off
    // a ClassBody child, not off the scope's own node). Both of the
    // AST walks below miss those two shapes. CB-60.
    const Node* enum_decl = d.enum_decl_node;
    // Scoped enum: owning_scope is the enum's introduced Class scope,
    // whose ast_node is the EnumDecl. Unscoped enum: owning_scope is
    // the enclosing namespace/block; walk up until we find a scope
    // whose ast_node is the EnumDecl that contains this Enumerator.
    if (!enum_decl) {
        for (const Scope* s = d.owning_scope; s; s = s->parent) {
            if (s->ast_node && s->ast_node->kind == NodeKind::EnumDecl) {
                for (const auto& c : s->ast_node->children) {
                    if (c.get() == d.ast_node) {
                        enum_decl = s->ast_node;
                        break;
                    }
                }
                if (enum_decl) break;
            }
        }
    }
    // Unscoped enum: the Enumerator's siblings live in the enclosing
    // scope, so the EnumDecl isn't on the owning_scope chain. Walk
    // the enclosing scope's AST children for an EnumDecl that lists
    // this Enumerator. CB-163.
    if (!enum_decl) {
        for (const Scope* s = d.owning_scope; s && !enum_decl; s = s->parent) {
            if (!s->ast_node) continue;
            const Node* container = s->ast_node;
            // NamespaceDecl's children = (NameRef, NamespaceBody).
            // The body holds the actual member decls.
            if (container->kind == NodeKind::NamespaceDecl
                && container->children.size() >= 2
                && container->children[1]
                && container->children[1]->kind == NodeKind::NamespaceBody) {
                container = container->children[1].get();
            }
            for (const auto& c : container->children) {
                if (!c || c->kind != NodeKind::EnumDecl) continue;
                for (const auto& ec : c->children) {
                    if (ec.get() == d.ast_node) {
                        enum_decl = c.get();
                        break;
                    }
                }
                if (enum_decl) break;
            }
        }
    }
    if (!enum_decl) return nullptr;
    // The name slot through the ONE layout reader (#1648): reading
    // "children[0] NameRef = the name" took the enum-base of `enum :
    // u64 { K }` for the enum's name, so K's type was `u64` itself —
    // not an enum at all. Every enum-specifier with a body now carries
    // a name (an unnamed one's is minted by the parser, rules/
    // enum_decl.cpp `unnamed_enum_name`), so K's type is the enum.
    const Node* name_child = ast_helpers::enum_decl_parts(*enum_decl).name;
    if (!name_child || name_child->kind != NodeKind::NameRef) return nullptr;
    auto nr = std::make_unique<Node>();
    nr->kind = NodeKind::NameRef;
    nr->text = name_child->text;
    nr->start_loc = d.ast_node ? d.ast_node->start_loc : SourceLocation{};
    nr->end_loc = d.ast_node ? d.ast_node->end_loc : SourceLocation{};
    // #1192 — the ENUM's own Declaration, stamped by scope-builder
    // next to `enum_decl_node`. The previous source, `d.owning_scope
    // ->owning_decl`, was wrong for BOTH flavours: a scoped enum's
    // introduced scope never had `owning_decl` set at all (scope
    // builder populates it for CLASS declarations only), so
    // `to_underlying<Scoped>` carried an unpinned argument; and an
    // UNSCOPED enum's `owning_scope` is the ENCLOSING scope, so
    // `struct Holder { enum Member { M0 }; };` pinned the synthesised
    // `NameRef Member` at `Holder` — a different entity. Both are the
    // "an enum type used as a template argument is unpinned" half of
    // #1192.
    nr->resolved_decl = d.enum_type_decl;
    // CB-163 — for a namespace-scoped enum, wrap the bare NameRef
    // in a QualifiedName(ns, E) so the inferred type matches a
    // param pattern spelled as `ns::E` (param-list keeps the
    // qualifier in the AST). Without this `infer_type(ns::X)`
    // yields plain `NameRef E` and `conversion_rank` rejects it
    // against the param's QualifiedName pattern.
    NodePtr typed = std::move(nr);
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (!s->ast_node) continue;
        if (s->ast_node->kind != NodeKind::NamespaceDecl) continue;
        if (s->ast_node->children.empty()
            || !s->ast_node->children[0]
            || s->ast_node->children[0]->kind != NodeKind::NameRef) continue;
        auto ns_ref = std::make_unique<Node>();
        ns_ref->kind = NodeKind::NameRef;
        ns_ref->text = s->ast_node->children[0]->text;
        ns_ref->start_loc = typed->start_loc;
        ns_ref->end_loc = typed->end_loc;
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = typed->start_loc;
        qn->end_loc = typed->end_loc;
        qn->resolved_decl = typed->resolved_decl;
        qn->children.push_back(std::move(ns_ref));
        qn->children.push_back(std::move(typed));
        typed = std::move(qn);
        // Only the immediate enclosing namespace matters for the
        // common `ns::E` shape; nested namespaces would need a
        // deeper walk but no current std-side surface exercises
        // that.
        break;
    }
    d.synthesized_type = std::move(typed);
    return d.synthesized_type.get();
}

}  // namespace deduce_internal

ReadThroughCaptures::ReadThroughCaptures() { ++t_read_through_captures; }
ReadThroughCaptures::~ReadThroughCaptures() { --t_read_through_captures; }

// The declaration of a variable template (or of a specialisation of one)
// inside what is registered for it.
static const Node* variable_declarator_of(const Node* n) {
    while (n && (n->kind == NodeKind::TemplateDecl
                 || n->kind == NodeKind::DeclModifierList)) {
        n = n->children.empty() ? nullptr : n->children.back().get();
    }
    return n && n->kind == NodeKind::VarDecl && !n->children.empty()
            && n->children[0]
        ? n : nullptr;
}

// Is `type`, which the primary template of the variable template `d` declares, the
// type in every specialisation too: `constexpr bool same<A, A> = true;`?
static bool every_specialization_declares(const Node& type, const Declaration& d, const SymbolTable& st) {
    if (type.kind != NodeKind::BuiltinType || ast_helpers::is_auto_builtin(type)) return false;
    const auto& specs = st.specializations_of(&d);
    return std::all_of(specs.begin(), specs.end(), [&](const Declaration* spec) {
        const Node* const vd = spec ? variable_declarator_of(spec->ast_node) : nullptr;
        return vd && vd->children[0]->kind == NodeKind::BuiltinType
            && vd->children[0]->keyword_id == type.keyword_id
            && vd->children[0]->type_modifiers == type.type_modifiers && spec->is_constexpr == d.is_constexpr;
    });
}

// Does `n` name something dependent? A `decltype` has the stamp of the pattern in an
// instance too.
static bool names_dependent_parameter(const Node& n) {
    if (n.is_dependent && n.kind != NodeKind::DecltypeExpr) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_dependent_parameter(*c); });
}

// Contract in deduce.h.
bool waits_for_class_of_variable(const Node& object, SymbolTable& st, const Scope* scope) {
    const Node* const id = ast_helpers::peel_parens(&object);
    if (!id || !value_category::names_variable_template(*id)) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    const NodePtr type = variable_template_specialization_type(*id, st, scope, registry);
    const Node* t = ast_helpers::peel_cv(type.get());
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
    if (t) t = ast_helpers::peel_cv(peel_type_alias_chain(ast_helpers::peel_cv(t), st, scope, registry));
    return t && t->kind == NodeKind::TemplateId && !type_mentions_dependent(*t)
        && !class_instance_for_type(*t, st, scope, registry) && request_class_instance(*t, st);
}

// `vt<args>` names a variable ([temp.pre]/1): its type is the declared type
// of the specialisation the arguments pick, with the arguments put in, and
// `const` when the declaration is `constexpr`. Null when `tid` names no
// variable template, or for what is not known yet (a dependent argument, an
// argument with no value yet).
NodePtr variable_template_specialization_type(const Node& tid, SymbolTable& st,
                                              const Scope* scope,
                                              const InstanceRegistry* registry) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back() && head.children.back()->resolved_decl) {
        d = head.children.back()->resolved_decl;
    }
    // `T::template k<int>`, `H<int>::b<char>`: the class named has it.
    if (const Declaration* named = semantics::template_of_named_class(tid, st))
        d = named;
    if (!d || d->kind != DeclKind::Variable || !d->is_template || !d->template_decl_node) return nullptr;
    const Node* vd = variable_declarator_of(d->ast_node);
    // `same<decltype(f(x)), int>` in an instance is a `bool` before `f(x)` has a type.
    const auto whatever_the_arguments = [&]() -> NodePtr {
        if (!vd || !every_specialization_declares(*vd->children[0], *d, st)) return nullptr;
        NodePtr ty = deep_copy(*vd->children[0]);
        qualify_constexpr_object(ty, *d, st, scope, registry);
        return ty;
    };
    if (type_mentions_dependent(*tid.children[1]))
        return names_dependent_parameter(*tid.children[1]) ? nullptr : whatever_the_arguments();
    const Declaration* used = d;
    SpecMatch match;
    if (!st.specializations_of(d).empty()) {
        match = select_specialization_for_template_id(st, *d, tid);
        if (match.spec) {
            used = match.spec;
            vd = variable_declarator_of(used->ast_node);
        } else {
            std::vector<const Node*> requested;
            for (const auto& a : tid.children[1]->children)
                requested.push_back(a.get());
            SpecMatch evaluated;
            bool undecided = false;
            semantics::pick_specialization_evaluating_args(st, *d, requested,
                                                           evaluated, &undecided);
            if (undecided) return whatever_the_arguments();
        }
    }
    if (!vd) return nullptr;
    auto instantiated = [&](const Node& written) -> NodePtr {
        if (used == d) {
            return type_mentions_dependent(written)
                ? expand_over_template_params(tid, *d, written)
                : deep_copy(written);
        }
        if (match.spec_mapping.empty() && match.spec_pack_mapping.empty())
            return deep_copy(written);
        SubstitutionResult sub = substitute(written, match.spec_mapping,
                                            match.spec_pack_mapping, st.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    };
    NodePtr ty = instantiated(*vd->children[0]);
    if (ty && ast_helpers::is_auto_builtin(*ast_helpers::peel_cv(ty.get()))) {
        // `auto` alone: the decayed type of the initialiser.
        const bool is_const = value_category::is_const_qualified_type(ty.get());
        NodePtr init = vd->children.size() >= 3 && vd->children[2]
            ? instantiated(*vd->children[2]) : nullptr;
        NodePtr of = init ? infer_type(*init, st, used->owning_scope, registry) : nullptr;
        const Node* object = of.get();
        if (object && object->kind == NodeKind::ReferenceType)
            object = object->children.empty() ? nullptr : object->children[0].get();
        object = ast_helpers::peel_cv(object);
        if (!object || object->kind == NodeKind::ArrayType
            || object->kind == NodeKind::FunctionType
            || type_mentions_dependent(*object)) {
            return nullptr;
        }
        ty = deep_copy(*object);
        if (is_const) {
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = KeywordId::Const;
            q->start_loc = tid.start_loc;
            q->end_loc = tid.end_loc;
            q->children.push_back(std::move(ty));
            ty = std::move(q);
        }
    }
    if (!ty || type_mentions_dependent(*ty)) return nullptr;
    qualify_constexpr_object(ty, *used, st, scope, registry);
    return ty;
}

// #3031 — see deduce.h.
void qualify_constexpr_object(NodePtr& ty, const Declaration& d,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (!ty || d.kind != DeclKind::Variable || !d.is_constexpr) return;
    const Node* bare = ast_helpers::peel_cv(ty.get());
    bare = ast_helpers::peel_cv(peel_type_alias_chain(bare, st, scope, registry));
    if (!bare || bare->kind == NodeKind::ReferenceType) return;
    // #3035 r2 — a decltype-specifier slot (`constexpr decltype((gv)) r =
    // gv;`, `constexpr decltype(rgv) r2 = gv;`) is a reference exactly
    // when the type it DENOTES is one: computed in the declaration's own
    // scope, where its operand's names are looked up. One it cannot
    // compute is left unqualified — not known to be an object.
    if (bare->kind == NodeKind::DecltypeExpr) {
        NodePtr denoted = infer_decltype_type(
            *bare, st, d.owning_scope ? d.owning_scope : scope, registry);
        const Node* dn = denoted ? ast_helpers::peel_cv(denoted.get()) : nullptr;
        if (!dn || dn->kind == NodeKind::ReferenceType) return;
    }
    // A const array is an array of const elements ([basic.type.qualifier]
    // /3), spelled the way `const int a[3]` parses: the `const` wraps the
    // innermost element, not the `ArrayType`.
    NodePtr* slot = &ty;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    if (value_category::is_const_qualified_type(slot->get())) return;
    auto qualified = std::make_unique<Node>();
    qualified->kind = NodeKind::QualifiedType;
    qualified->keyword_id = KeywordId::Const;
    qualified->start_loc = (*slot)->start_loc;
    qualified->end_loc = (*slot)->end_loc;
    qualified->children.push_back(std::move(*slot));
    *slot = std::move(qualified);
}

// #1203 — see deduce.h. The ONE place that answers "what type does
// this `decltype(expr)` denote", shared by the registry-key reduction
// (instantiate_aliases.cpp) and the IR type lowerer (lower_type.cpp).
// #2867 — see deduce.h.
bool names_local_hidden_from(const Node& operand, SymbolTable& st,
                                 const Scope* scope, int depth) {
    if (depth > 64 || operand.kind == NodeKind::LambdaExpr) return false;
    if (operand.kind == NodeKind::NameRef && operand.resolved_decl) {
        const Declaration* pin = operand.resolved_decl;
        if (pin->kind == DeclKind::Variable && pin->ast_node
            && pin->ast_node->kind == NodeKind::ParamDecl) {
            const Declaration* found = lookup_name_decl(operand, st, scope);
            if (found && found != pin && found->ast_node
                && found->ast_node->kind != NodeKind::ParamDecl) {
                return true;
            }
        }
        // A lambda that names a local variable in the operand only has no
        // capture of it: what is found instead is a global.
        if (pin->kind == DeclKind::Variable && pin->owning_scope
            && (pin->owning_scope->kind == ScopeKind::Block || pin->owning_scope->kind == ScopeKind::Function)) {
            const Declaration* found = lookup_name_decl(operand, st, scope);
            if (found && found != pin && found->owning_scope
                && (found->owning_scope->kind == ScopeKind::Global
                    || found->owning_scope->kind == ScopeKind::Namespace)) return true;
            // `reverse_iterator<decltype(t.end())>` for a variable `t` of `main`, asked inside a member function that
            // has a `t` of its own. The variable of a template is another one in each instance: there the name decides, as it
            // does where the pattern's variable is found for that of an instance, `v` in `requires(T& t) { v(t); }`.
            const auto function_around = [](const Scope* s) {
                while (s && s->kind != ScopeKind::Function) s = s->parent;
                return s;
            };
            const auto copy_of = [](const Node* a, const Node* b) {
                return a && b && a->start_loc.offset == b->start_loc.offset && a->start_loc.line == b->start_loc.line
                    && a->start_loc.column == b->start_loc.column;
            };
            if (found && found != pin && found->kind == DeclKind::Variable && !scope_inside_template(pin->owning_scope)
                && !copy_of(found->ast_node, pin->ast_node)) {
                const Scope* const other = function_around(found->owning_scope);
                if (other && other != function_around(pin->owning_scope)) return true;
            }
            // `decltype(b)` of an instance asked from the pattern: `auto b = Box(x);` has its type in the instance only.
            const auto has_type = [](const Declaration& d) {
                return d.ast_node && !d.ast_node->children.empty() && d.ast_node->children[0]
                    && !type_contains_auto_anchor(*d.ast_node->children[0]) && !tree_has_dependent_name_ref(*d.ast_node->children[0]);
            };
            if (found && found != pin && found->ast_node && copy_of(found->ast_node, pin->ast_node)
                && has_type(*pin) && !has_type(*found)) return true;
        }
    }
    for (const auto& c : operand.children) {
        if (c && names_local_hidden_from(*c, st, scope, depth + 1))
            return true;
    }
    return false;
}

// How the lambda with the captures `list` holds the variable `name` that it uses.
enum class Holds { Nothing, Copy, Reference };
static Holds how_lambda_holds(const Node& lambda, std::string_view name) {
    const Node* const list = lambda.children.empty() ? nullptr : lambda.children[0].get();
    if (!list || list->kind != NodeKind::CaptureList) return Holds::Nothing;
    for (const auto& c : list->children) {
        if (c && c->kind == NodeKind::Capture && c->keyword_id != KeywordId::This
            && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef && c->children[0]->text == name)
            return c->is_pack ? Holds::Reference : Holds::Copy;
    }
    return list->punct_id == PunctuatorId::Assign ? Holds::Copy
        : list->punct_id == PunctuatorId::Amp ? Holds::Reference : Holds::Nothing;
}

// Is `v`, named in the scope `from`, a `const` lvalue because of the closures
// around it ([expr.prim.id.unqual]/3)? The innermost lambda that copies it says
// so by the absence of `mutable`, whether it has a capture of `v` or (`[=] {
// decltype((v)) }` with no other use) would have one. When that one is `mutable`,
// its member has the type of what it copies: of the variable `entity`, except
// that a lambda in between which captures by reference refers to the `const`
// member of a closure (`[v] { [&] { [v]() mutable { decltype((v)) } } }`).
bool names_const_copy(const Declaration& v, const Declaration& entity, const Scope* from) {
    const auto by_lambda = [](const Scope* s) {
        return s && s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr;
    };
    const Scope* stop = entity.owning_scope;
    if (stop && stop->kind == ScopeKind::Class) stop = stop->lambda_enclosing;
    else if (stop && entity.ast_node && entity.ast_node->kind == NodeKind::Capture) stop = stop->parent;
    bool by_reference = true;
    bool inside = true;   // the scope that declares `v` is still to come
    const Node* function = nullptr;
    for (const Scope* s = from; s != stop;) {
        const auto* const own = s ? s->find_direct(v.name) : nullptr;
        const Node* const node = own && !own->empty() && own->front() ? own->front()->ast_node.get() : nullptr;
        // A closure made already: its call operator is the function around.
        const bool closure = s && s->kind == ScopeKind::Class && s->lambda_enclosing && function
            && node && node->kind == NodeKind::VarDecl && !node->children.empty() && node->children[0];
        // Another class, and a declaration of that name: `v` is the one of a copy
        // of this lambda.
        if (!s || (!closure && (s->kind == ScopeKind::Class
                                || (node && node->kind != NodeKind::Capture && s != v.owning_scope)))) {
            if (!inside || !by_lambda(v.owning_scope)) return false;
            s = v.owning_scope;
        }
        if (s == v.owning_scope) inside = false;
        if (s->kind == ScopeKind::Function) function = s->ast_node;
        const Holds holds = closure
            ? node->children[0]->kind == NodeKind::ReferenceType ? Holds::Reference : Holds::Copy
            : by_lambda(s) ? how_lambda_holds(*s->ast_node, v.name) : Holds::Nothing;
        if (holds == Holds::Reference) by_reference = true;
        if (holds == Holds::Copy) {
            if (by_reference && (closure ? function->keyword_id == KeywordId::Const
                                         : lambda_call_operator_is_const(*s->ast_node))) return true;
            by_reference = false;
        }
        s = closure ? s->lambda_enclosing : s->parent;
    }
    return false;
}

// `[v = e] { decltype(v) }`, asked in the lambda itself, whose closure has the
// member: what `auto v = e;` deduces ([expr.prim.lambda.capture]/6), and for
// `decltype((v))` a reference to it, const unless the lambda is `mutable`. The
// second goes for `[v]` too, whose member has the type of the variable, also when
// an enclosing lambda holds that by copy or by reference. Null for any other
// operand.
NodePtr type_of_copied_capture(const Node& operand, SymbolTable& st, const Scope* from) {
    const Node* const name = ast_helpers::peel_parens(&operand);
    const Declaration* const d = name && name->kind == NodeKind::NameRef ? name->resolved_decl : nullptr;
    const Node* const cap = d ? d->ast_node.get() : nullptr;
    const Scope* const body = d ? d->owning_scope : nullptr;
    if (!cap || !body) return nullptr;
    // The member of a closure made already: a lambda in it has a copy, or the
    // member has no type yet.
    bool member = false;
    if (cap->kind == NodeKind::VarDecl && body->kind == ScopeKind::Class && body->lambda_enclosing
        && name != &operand && !cap->children.empty() && cap->children[0]) {
        member = type_contains_auto_anchor(*cap->children[0]);
        for (const Scope* s = from; s && s != body; s = s->parent)
            member = member || (s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr
                                && how_lambda_holds(*s->ast_node, d->name) == Holds::Copy);
    }
    if (!member
        && (cap->kind != NodeKind::Capture || cap->is_pack || cap->punct_id != PunctuatorId::Invalid
            || !body->parent || !body->ast_node || body->ast_node->kind != NodeKind::LambdaExpr)) return nullptr;
    NodePtr type;
    const Declaration* entity = d;
    if (!member && cap->children.size() == 2 && cap->children[1]) {
        Node var;
        var.kind = NodeKind::VarDecl;
        var.start_loc = cap->start_loc;
        var.end_loc = cap->end_loc;
        auto placeholder = std::make_unique<Node>();
        placeholder->kind = NodeKind::BuiltinType;
        placeholder->keyword_id = KeywordId::Auto;
        var.children.push_back(std::move(placeholder));
        var.children.push_back(deep_copy(*cap->children[0]));
        var.children.push_back(deep_copy(*cap->children[1]));
        if (resolve_auto_var_decl(var, st, body->parent)) type = std::move(var.children[0]);
    } else if ((member || cap->children.size() == 1) && name != &operand) {
        entity = entity_behind_capture(st, *d, name->tu_order);
        if (!entity) entity = init_capture_behind(st, *d, name->tu_order);
        if (!entity || (entity == d && !member) || entity->ast_node->is_pack) return nullptr;
        Node of_entity;
        of_entity.kind = NodeKind::DecltypeExpr;
        of_entity.start_loc = operand.start_loc;
        of_entity.end_loc = operand.end_loc;
        of_entity.children.push_back(deep_copy(*name));
        of_entity.children[0]->resolved_decl = const_cast<Declaration*>(entity);
        type = infer_decltype_type(of_entity, st, nullptr, nullptr);
        if (type && type->kind == NodeKind::ReferenceType && !type->children.empty()) {
            NodePtr referent = std::move(type->children[0]);
            type = std::move(referent);
        }
    }
    if (!type || type_contains_auto_anchor(*type) || type_mentions_dependent(*type)) return nullptr;
    if (name == &operand) return type;
    const auto around = [&](NodeKind kind, NodePtr inner) {
        auto out = std::make_unique<Node>();
        out->kind = kind;
        out->start_loc = operand.start_loc;
        out->end_loc = operand.end_loc;
        out->children.push_back(std::move(inner));
        return out;
    };
    if (names_const_copy(*d, *entity, from)) {
        type = around(NodeKind::QualifiedType, std::move(type));
        type->keyword_id = KeywordId::Const;
    }
    type = around(NodeKind::ReferenceType, std::move(type));
    type->punct_id = PunctuatorId::Amp;
    return type;
}

AutoTypesKept::AutoTypesKept() { ++t_auto_types.users; }
AutoTypesKept::~AutoTypesKept() {
    if (--t_auto_types.users == 0) t_auto_types.known.clear();
}
void AutoTypesKept::initializer_resolved(const Node& variable) {
    if (t_auto_types.users) t_auto_types.known[variable.serial] = {};
}

// Declared in deduce.h.
//
// We synthesize a `TemplateId(NameRef("initializer_list"),
// T)` carrying the element type — downstream lookups
// (qualified-name in `std`, lower-var-decl) recognise the
// shape via `text == "initializer_list"`. The element
// type is inferred from the first element; mixed-type
// lists fall back to the first element's type and rely
// on the parser's brace-init coercion.
NodePtr infer_initializer_list_type(const Node& expr, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry) {
    if (expr.children.empty()) return nullptr;
    const Node* first = expr.children[0].get();
    if (!first) return nullptr;
    NodePtr elem_t = infer_type(*first, st, scope, registry);
    if (!elem_t) return nullptr;
    // #1453 — the element type may still SPELL the `auto`
    // placeholder: `&lhs_lv` where `auto lhs_lv = f();` has
    // not been deduced on this hop infers `auto*`. #577's
    // rule (resolve_auto.cpp) already refuses such a
    // non-answer, but only along the ANCHOR chain
    // (`contains_auto_anchor` walks Reference / Qualified /
    // Pointer wrappers), and an `auto` buried in a
    // TemplateArgList is not on it: the slot was stamped
    // `initializer_list<auto*>`, which is no longer an
    // anchor, so no later hop ever re-asked. `__range` then
    // had no class, `__it = __range.begin()` no type, and
    // `for (const IrNodePtr* side : {&lhs_lv, &rhs})` — the
    // shape cpplet's own `lower_binary_op` writes twice —
    // trapped at run time on `<untyped>.begin`. Refuse the
    // synthesis instead: the slot keeps its `auto` anchor and
    // the next `resolve_auto_types` hop asks again, by which
    // time the element's own `auto` is deduced.
    if (type_spells_auto_placeholder(*elem_t)) return nullptr;
    // [temp.deduct.call]/1 — the element type is DEDUCED from the element
    // (P is `T`): `{r}` with `const int& r` makes `initializer_list<int>`.
    while ((elem_t->kind == NodeKind::ReferenceType
            || elem_t->kind == NodeKind::QualifiedType)
           && !elem_t->children.empty() && elem_t->children[0]) {
        NodePtr inner = std::move(elem_t->children[0]);
        elem_t = std::move(inner);
    }
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = expr.start_loc;
    tid->end_loc = expr.end_loc;
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    head->text = "initializer_list";
    head->start_loc = expr.start_loc;
    head->end_loc = expr.start_loc;
    // Pin the head to std::initializer_list so consumers that
    // introspect the receiver type (the requires-expr member
    // check in constraint.cpp) resolve it from ANY scope —
    // an unpinned head only resolves where `initializer_list`
    // is visible unqualified, and the fail-open default then
    // satisfied both cbegin/begin CPO overloads (#495).
    {
        LookupRequest req;
        req.path = {std::string_view("std"),
                    std::string_view("initializer_list")};
        req.from_scope = &st.root();
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            if (d && d->kind == DeclKind::Type) {
                head->resolved_decl = d;
                break;
            }
        }
    }
    tid->children.push_back(std::move(head));
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = expr.start_loc;
    args->end_loc = expr.end_loc;
    args->children.push_back(std::move(elem_t));
    tid->children.push_back(std::move(args));
    return tid;
}
