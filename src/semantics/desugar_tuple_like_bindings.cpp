#include "semantics/desugar_tuple_like_bindings.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <string>

namespace {

int sb_counter = 0;

// #2678 — set once the early pass leaves ANY structured binding in
// place (member-wise, or not yet decidable). Every structured binding a
// later tree can hold is a copy of one the early pass saw (instance
// bodies, `template for` expansions), so while this is false the late
// pass has nothing to look at and skips its walk. Sticky on purpose:
// never reset, so no run order can hide a binding from the late pass.
bool sbd_left_in_place = false;

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = make_node(NodeKind::IntegerLit, src);
    n->int_value = v;
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = make_node(NodeKind::BuiltinType, src);
    n->keyword_id = KeywordId::Auto;
    return n;
}

// `cv auto` — `auto` wrapped in `volatile` then `const` when asked.
NodePtr make_cv_auto_type(const Node& src, bool is_const, bool is_volatile) {
    NodePtr core = make_auto_type(src);
    if (is_volatile) {
        auto q = make_node(NodeKind::QualifiedType, src);
        q->keyword_id = KeywordId::Volatile;
        q->children.push_back(std::move(core));
        core = std::move(q);
    }
    if (is_const) {
        auto q = make_node(NodeKind::QualifiedType, src);
        q->keyword_id = KeywordId::Const;
        q->children.push_back(std::move(core));
        core = std::move(q);
    }
    return core;
}

// `[cv] auto&` — ReferenceType (stamped `&`) wrapping `[cv] auto`.
NodePtr make_auto_ref_type(const Node& src, bool is_const = false,
                           bool is_volatile = false) {
    auto n = make_node(NodeKind::ReferenceType, src);
    n->punct_id = PunctuatorId::Amp;
    n->children.push_back(make_cv_auto_type(src, is_const, is_volatile));
    return n;
}

NodePtr make_var_decl(NodePtr type, std::string_view name,
                        NodePtr init, const Node& src) {
    auto n = make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(make_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

// `arg.get<I>()` — the [dcl.struct.bind]/4.2 MEMBER form:
// CallExpr(MemberAccess(NameRef arg, TemplateId(NameRef get,
// TemplateArgList(I))), ArgList()).
NodePtr make_member_get_call(std::int64_t index,
                              std::string_view arg_name,
                              const Node& src) {
    auto tid = make_node(NodeKind::TemplateId, src);
    tid->children.push_back(make_name_ref("get", src));
    auto args_t = make_node(NodeKind::TemplateArgList, src);
    args_t->children.push_back(make_int_lit(index, src));
    tid->children.push_back(std::move(args_t));

    auto ma = make_node(NodeKind::MemberAccess, src);
    ma->punct_id = PunctuatorId::Dot;
    ma->children.push_back(make_name_ref(arg_name, src));
    ma->children.push_back(std::move(tid));

    auto call = make_node(NodeKind::CallExpr, src);
    call->children.push_back(std::move(ma));
    call->children.push_back(make_node(NodeKind::ArgList, src));
    return call;
}

// `get<I>(arg)` — CallExpr(TemplateId(NameRef get, TemplateArgList(I)),
// ArgList(NameRef arg)).
NodePtr make_get_call(std::int64_t index, std::string_view arg_name,
                       const Node& src) {
    auto callee = make_node(NodeKind::TemplateId, src);
    callee->children.push_back(make_name_ref("get", src));
    auto args_t = make_node(NodeKind::TemplateArgList, src);
    args_t->children.push_back(make_int_lit(index, src));
    callee->children.push_back(std::move(args_t));

    auto call = make_node(NodeKind::CallExpr, src);
    call->children.push_back(std::move(callee));
    auto args = make_node(NodeKind::ArgList, src);
    args->children.push_back(make_name_ref(arg_name, src));
    call->children.push_back(std::move(args));
    return call;
}

// True iff `type_spec`'s outermost shape includes a ReferenceType
// wrapper (handles `auto&`, `auto&&`, `const auto&`).
bool type_spec_has_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) return true;
    if (t.kind == NodeKind::QualifiedType && !t.children.empty()) {
        return type_spec_has_reference(*t.children[0]);
    }
    return false;
}

// Resolve `std::tuple_size` from `scope` and return its primary
// template Declaration. Skips through using-directives and re-opens
// — the std namespace is shared across every header that contributes
// to the tuple-like surface.
Declaration* find_tuple_size_primary(SymbolTable& st, const Scope* scope) {
    LookupRequest req;
    req.path = {std::string_view{"std"}, std::string_view{"tuple_size"}};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->is_template
            && !d->is_specialization) {
            return const_cast<Declaration*>(d);
        }
    }
    return nullptr;
}

// True iff the user opted into tuple-like decomposition for
// `src_type` by providing a `std::tuple_size<src_type>`
// specialisation. This is the [dcl.struct.bind]/4.1 trigger —
// stricter than a naive "is `get` callable?" check, and the
// reason we land the rewrite over `std::pair` / `std::tuple` (and
// any user type that opts in) without disturbing aggregate-source
// decomposition for ordinary structs.
//
// [dcl.struct.bind]/4 asks more than "a specialisation exists": the
// selected `std::tuple_size<E>` must name a COMPLETE class type with a
// member named `value`. A declared-only specialisation
// (`template<> struct tuple_size<S>;`) or a defined one without `value`
// (`template<> struct tuple_size<S> {};`) leaves E to the member-wise
// protocol (#2678 r3).
//
// We do NOT read `::value` (the binding count) because cpplet's
// constexpr folder doesn't yet resolve `integral_constant<…>::value`
// inside an unevaluated probe — the binding count comes from the
// user's `auto [a, b, …]` arity instead, and a count mismatch
// shows up as a `get<N>` resolution failure further down. Only the
// member's NAME is required here.
bool has_tuple_size_spec(SymbolTable& st, const Scope* scope,
                         const Node& src_type, int depth = 0);

// True iff `n` mentions a name `mapping` binds (a template parameter of
// the matched partial specialisation).
bool mentions_mapped_name(const Node& n, const SubstitutionMap& mapping) {
    if (n.kind == NodeKind::NameRef && mapping.count(n.text)) return true;
    for (const auto& c : n.children)
        if (c && mentions_mapped_name(*c, mapping)) return true;
    return false;
}

// #2678 r4 — a base of the selected specialisation that is itself
// `std::tuple_size<X>` (std/'s `tuple_size<const T> : tuple_size<T>`,
// [tuple.helper]/4) holds `value` exactly when `std::tuple_size<X>`
// does, so the answer is that question re-asked — never "a base the
// walk cannot read". X is the base's argument under the
// specialisation's own mapping: a bare template parameter (`T` -> the
// bound type) or an argument that names no parameter at all. Returns
// -1 when no base is such a `tuple_size` (or its argument is some
// other dependent shape), else 0 / 1.
int tuple_size_base_answer(SymbolTable& st, const Scope* scope,
                           const Declaration& spec,
                           const Declaration& primary,
                           const SubstitutionMap& mapping, int depth) {
    if (!spec.ast_node) return -1;
    for (const auto& b : spec.ast_node->children) {
        if (!b || b->kind != NodeKind::BaseSpec) continue;
        const Node* tid = nullptr;
        for (const auto& c : b->children)
            if (c && c->kind == NodeKind::TemplateId) { tid = c.get(); break; }
        if (!tid || tid->children.size() < 2 || !tid->children[0]
            || !tid->children[1]
            || tid->children[1]->kind != NodeKind::TemplateArgList
            || tid->children[1]->children.size() != 1
            || !tid->children[1]->children[0])
            continue;
        // Does the base's template name denote the same primary?
        LookupRequest req;
        const Node& head = *tid->children[0];
        if (head.kind == NodeKind::NameRef) {
            req.path = {head.text};
        } else if (head.kind == NodeKind::QualifiedName) {
            for (const auto& c : head.children)
                if (c && c->kind == NodeKind::NameRef) req.path.push_back(c->text);
        }
        if (req.path.empty() || req.path.back() != "tuple_size") continue;
        req.from_scope = spec.owning_scope;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        bool same = false;
        for (const Declaration* d : res.candidates) same = same || d == &primary;
        if (!same) continue;
        const Node& arg = *tid->children[1]->children[0];
        const Node* x = nullptr;
        if (arg.kind == NodeKind::NameRef) {
            auto it = mapping.find(arg.text);
            if (it != mapping.end()) x = it->second;
        }
        if (!x && !mentions_mapped_name(arg, mapping)) x = &arg;
        if (!x) return -1;
        return has_tuple_size_spec(st, scope, *x, depth + 1) ? 1 : 0;
    }
    return -1;
}

bool tuple_size_spec_names_value(SymbolTable& st, const Scope* scope,
                                 const Declaration& primary,
                                 const SpecMatch& match, int depth) {
    const Declaration& spec = *match.spec;
    // A class scope exists only for a definition: a declared-only
    // specialisation has none, so it is incomplete.
    const Scope* body = class_scope_of(spec);
    if (!body) return false;
    if (body->find_direct("value")) return true;
    if (int via_base = tuple_size_base_answer(st, scope, spec, primary,
                                              match.spec_mapping, depth);
        via_base >= 0)
        return via_base == 1;
    // Inherited — the usual spelling is `: integral_constant<size_t, N>`,
    // whose instance may not exist yet at build_scopes time, hence the
    // primary's members. A base the walk cannot read (`undecided`) might
    // hold `value`: nothing is proven, so the specialisation is trusted,
    // as it always was.
    std::vector<Declaration*> found;
    bool ambiguous = false;
    bool undecided = false;
    collect_class_base_members(&spec, "value", found, ambiguous, &undecided,
                               /*inspect_primary_members=*/true);
    return !found.empty() || undecided;
}

bool has_tuple_size_spec(SymbolTable& st, const Scope* scope,
                         const Node& src_type, int depth) {
    // Reached only through `tuple_size_base_answer`: the caller's own
    // specialisation exists and forwards to `tuple_size<X>`. Past the
    // cap the chain is undecided, and an undecided base is TRUSTED, as
    // `tuple_size_spec_names_value` trusts a base it cannot read —
    // answering "no" here sent a deep forwarding chain (`W<W<…<A>…>>`,
    // nine levels) to the member-wise protocol (#2678 r5).
    if (depth > 8) return true;
    Declaration* primary = find_tuple_size_primary(st, scope);
    if (!primary) return false;
    std::vector<const Node*> args = {&src_type};
    SpecMatch match = select_specialization(st, *primary, args);
    return match.spec != nullptr
        && tuple_size_spec_names_value(st, scope, *primary, match, depth);
}

}  // namespace

bool is_tuple_like_binding_source(SymbolTable& st, const Scope* scope,
                                  const Node& source_type) {
    const Node* t = &source_type;
    while ((t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType)
           && t->children.size() == 1 && t->children[0]) {
        t = t->children[0].get();
    }
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return false;
    }
    return has_tuple_size_spec(st, scope, *t);
}

namespace {

// [dcl.struct.bind]/4.2 — WHICH `get` the decomposition calls is not a
// preference, it is a lookup: "if the qualified-id E::get names at
// least one declaration that is a function template … `e.get<i>()`;
// otherwise `get<i>(e)` with only ADL considered". The two forms are
// NOT interchangeable — a class whose `get` is a member has no free
// `get` for ADL to find (the call then resolves to nothing, and cpplet
// lowered `get<0>` as a TYPE: `reference to a type that did not lower:
// get<...>&`), and a namespace-scope `get` is invisible to member
// lookup. So ask the same question the standard asks.
//
// The question is asked of the CLASS's own scope, with `find_direct`
// and not `lookup(…, LookupKind::MemberAccess)`: the latter continues
// into the enclosing namespace when the class scope has no `get`, so a
// type whose `get` is the free one at global scope (the shape
// tests/unit/tree_interp/structured_binding_tuple_like.in pins) would
// answer "member" and be decomposed through `__sb.get<0>()`, which it
// has no member to satisfy. A `get` inherited from a base is the
// residue this leaves — it still takes the ADL arm.
//
// "a function template" is not the whole condition. /4.2 asks for a
// function template "whose FIRST template parameter is a non-type
// parameter", because the form it licenses spells the INDEX as that
// first argument (`e.get<i>()`). A member `template<class T> T get()`
// — the variant-like accessor — is a function template too, and
// taking the member arm for it binds `T = 0` at a TYPE parameter: a
// valid program (a member `get<T>` beside a free `get<I>`) trapped.
// So reach the hit's wrapping `TemplateDecl` (`Declaration::
// template_decl_node`; children = (TemplateParamList, decl) —
// ast.h:260-261) and ask what parameter 0 is.
//
// The quantifier is the standard's too: /4.2 says the qualified-id
// names "at least ONE declaration" of such a template, so a single
// qualifying member decides the whole decomposition — a class
// carrying both `template<class T> get()` and `template<size_t I>
// get()` takes the member arm.
bool get_decl_is_index_first_template(const Declaration* d) {
    if (!d || d->kind != DeclKind::Function || !d->is_template) return false;
    const Node* td = d->template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty())
        return false;
    const Node* params = td->children[0].get();
    if (!params || params->kind != NodeKind::TemplateParamList ||
        params->children.empty())
        return false;
    const Node* first = params->children[0].get();
    return first && first->kind == NodeKind::TemplateNonTypeParam;
}

bool class_has_member_get(SymbolTable& st, const Scope* scope,
                            const Node& src_type) {
    const Declaration* cls = class_decl_for_type(src_type, st, scope,
                                                   nullptr);
    if (!cls || !cls->ast_node) return false;
    Scope* cls_scope = st.scope_for(cls->ast_node);
    if (!cls_scope) return false;
    const auto* hit = cls_scope->find_direct(std::string_view{"get"});
    if (!hit) return false;
    for (const Declaration* d : *hit) {
        if (get_decl_is_index_first_template(d)) return true;
    }
    return false;
}

// #2300 T7e stage 4 — [dcl.struct.bind]/4: binding `i` is a
// "reference to Ti", Ti = `std::tuple_element<i, E>::type` — NOT the
// type `get<i>` happens to return. The rewrite spells every binding
// `auto&` (the type of `get<i>`'s result), which is the same type for
// every std:: tuple-like class, but not for a user specialisation whose
// `tuple_element` names another type (`tuple_element<0, Q>::type` =
// `const long long` beside a `get` returning `const int&`: the binding
// must be a `const long long&` to a converted temporary).
//
// Answered only from a POSITIVE fact: an EXPLICIT (full) specialisation
// `std::tuple_element<i, src>` whose body says `using type = T;` with T
// a builtin arithmetic type (cv allowed) — a type node that means the
// same thing wherever it is copied. Anything else (a partial
// specialisation, a class / enum / alias `T`, no specialisation) keeps
// `auto&`.
const Node* tuple_element_builtin_type(SymbolTable& st, const Scope* scope,
                                        std::int64_t index,
                                        const Node& src_type,
                                        const Node& src) {
    LookupRequest req;
    req.path = {std::string_view{"std"}, std::string_view{"tuple_element"}};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    const Declaration* primary = nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->is_template && !d->is_specialization) {
            primary = d;
            break;
        }
    }
    if (!primary) return nullptr;
    NodePtr idx = make_int_lit(index, src);
    std::vector<const Node*> args = {idx.get(), &src_type};
    SpecMatch match = select_specialization(st, *primary, args);
    if (!match.spec || !match.spec_mapping.empty() || match.ambiguous
        || !match.spec->ast_node) return nullptr;
    const Node* body = nullptr;
    for (const auto& c : match.spec->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) return nullptr;
    for (const auto& m : body->children) {
        if (!m || m->kind != NodeKind::UsingAliasDecl || m->children.size() < 2
            || !m->children[0] || m->children[0]->text != "type" || !m->children[1])
            continue;
        const Node* t = m->children[1].get();
        const Node* core = t;
        if (core->kind == NodeKind::QualifiedType && !core->children.empty())
            core = core->children[0].get();
        if (!core || core->kind != NodeKind::BuiltinType
            || core->keyword_id == KeywordId::Auto || core->keyword_id == KeywordId::Void)
            return nullptr;
        return t;
    }
    return nullptr;
}

// True iff the user's type-specifier carries `q_kw` (`const` in
// `const auto&`, `volatile` in `volatile auto`).
bool type_spec_has_cv(const Node& t, KeywordId q_kw) {
    if (t.kind == NodeKind::QualifiedType && t.keyword_id == q_kw)
        return true;
    for (const auto& c : t.children)
        if (c && (c->kind == NodeKind::QualifiedType || c->kind == NodeKind::ReferenceType)
            && type_spec_has_cv(*c, q_kw))
            return true;
    return false;
}

// Locate the existing binding Declaration for `name` registered by
// scope_builder against `sbd_ast`. Returns nullptr if not found
// (shouldn't happen for well-formed input).
Declaration* find_binding_decl(Scope* parent, std::string_view name,
                                 const Node& sbd_ast) {
    if (!parent) return nullptr;
    const auto* hit = parent->find_direct(name);
    if (!hit) return nullptr;
    for (Declaration* d : *hit) {
        if (d->ast_node == &sbd_ast) return d;
    }
    return nullptr;
}

// Build the rewritten statement list. Returns a vector of NodePtrs
// that the walker splices in place of the original SBD.
//
// The shape we produce, for `auto[&]? [a, b, …] = init;`:
//     auto[&]? __sb_K = init;
//     auto& a = get<0>(__sb_K);
//     auto& b = get<1>(__sb_K);
//     …
//
// `auto&` is forced on the per-binding VarDecls regardless of the
// user-written qualifier — `get<I>` returns a reference, so binding
// it through `auto&` preserves write-through semantics. The
// hidden `__sb`'s qualifier mirrors the user's: `auto&` source →
// `auto& __sb` referencing init, plain `auto` → `auto __sb` copying,
// with the WRITTEN cv on `auto` either way (`const auto& __sb`); the
// initializer's own cv reaches `auto&` through deduction.
std::vector<NodePtr> build_rewrite(SymbolTable& st,
                                     Scope* parent_scope,
                                     Node& sbd,
                                     const std::vector<const Node*>& names,
                                     bool member_get,
                                     const Node* src_type,
                                     bool src_const,
                                     bool src_volatile) {
    std::vector<NodePtr> out;
    const Node& type_spec = *sbd.children[0];
    NodePtr init_owned = std::move(sbd.children[2]);

    int k = ++sb_counter;
    std::string_view sb_name = st.intern("__sb_tl_" + std::to_string(k));

    // Hidden `__sb_K` VarDecl, declared with the declaration's own cv
    // (#2679): `get<i>` is called on `e`, so a `const auto& [k, v]` over
    // a non-const pair must reach the const `get` overload —
    // `tuple_element<i, const X>` — exactly as a const source does. Only
    // the WRITTEN cv is spelled: a const initializer's reaches `auto&`
    // by deduction, also through an alias (`using CT = const T;`) that
    // a spelled `const` would double.
    const bool written_const = type_spec_has_cv(type_spec, KeywordId::Const);
    const bool written_volatile =
        type_spec_has_cv(type_spec, KeywordId::Volatile);
    NodePtr sb_type;
    if (type_spec_has_reference(type_spec)) {
        sb_type = make_auto_ref_type(sbd, written_const, written_volatile);
    } else {
        sb_type = make_cv_auto_type(sbd, written_const, written_volatile);
    }
    NodePtr sb_vd = make_var_decl(std::move(sb_type), sb_name,
                                    std::move(init_owned), sbd);
    Node* sb_vd_ptr = sb_vd.get();

    // Register Declaration for __sb_K so name lookup finds it from
    // the `get<I>(__sb_K)` call sites below.
    Declaration* sb_decl = st.make_declaration(sb_name,
                                                  DeclKind::Variable,
                                                  parent_scope, sb_vd_ptr);
    sb_decl->location = sbd.start_loc;
    (void)sb_decl;
    out.push_back(std::move(sb_vd));

    // One VarDecl per binding name: `auto& <name> = get<i>(__sb_K);`.
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!names[i]) continue;
        std::string_view bname = names[i]->text;
        std::int64_t idx = static_cast<std::int64_t>(i);
        NodePtr btype;
        const Node* te = src_type
            ? tuple_element_builtin_type(st, parent_scope, idx, *src_type, sbd)
            : nullptr;
        if (te) {
            NodePtr elem = deep_copy(*te);
            // E = `cv src` — written (`const auto& [a, b]`) or, for a
            // reference binding, the source's own (#2588):
            // [tuple.helper] adds the cv.
            const auto add_cv = [&](KeywordId q_kw) {
                for (const Node* w = elem.get();
                     w && w->kind == NodeKind::QualifiedType;
                     w = w->children.empty() ? nullptr
                                             : w->children[0].get()) {
                    if (w->keyword_id == q_kw) return;
                }
                auto q = make_node(NodeKind::QualifiedType, sbd);
                q->keyword_id = q_kw;
                q->children.push_back(std::move(elem));
                elem = std::move(q);
            };
            if (src_volatile) add_cv(KeywordId::Volatile);
            if (src_const) add_cv(KeywordId::Const);
            btype = make_node(NodeKind::ReferenceType, sbd);
            btype->punct_id = PunctuatorId::Amp;
            btype->children.push_back(std::move(elem));
        } else {
            btype = make_auto_ref_type(sbd);
        }
        NodePtr bvd = make_var_decl(
            std::move(btype), bname,
            member_get ? make_member_get_call(idx, sb_name, sbd)
                       : make_get_call(idx, sb_name, sbd),
            sbd);
        Node* bvd_ptr = bvd.get();
        bvd_ptr->is_tuple_like_binding = true;

        // Re-point the existing binding Declaration at the new
        // VarDecl so the lowerer's `lower_var_decl` (which keys
        // `var_map_` by `d->ast_node == &n`) finds it.
        if (Declaration* d = find_binding_decl(parent_scope, bname, sbd)) {
            d->ast_node = bvd_ptr;
            d->synthesized_type.reset();
        }
        out.push_back(std::move(bvd));
    }
    return out;
}

// Splice `replacement` (a list of statements) into `parent.children`
// at position `idx`, replacing exactly one node. Returns the number
// of nodes inserted (so the caller can advance the walk index).
std::size_t splice_at(Node& parent, std::size_t idx,
                        std::vector<NodePtr> replacement) {
    parent.children.erase(parent.children.begin()
                           + static_cast<std::ptrdiff_t>(idx));
    parent.children.insert(parent.children.begin()
                            + static_cast<std::ptrdiff_t>(idx),
                            std::make_move_iterator(replacement.begin()),
                            std::make_move_iterator(replacement.end()));
    return replacement.size();
}

struct Walker {
    SymbolTable& st;
    Scope* current = nullptr;
    // #2678 — null for the early pass (build_scopes time: no instance
    // exists yet); the late pass hands the registry so `infer_type`
    // reaches a function template instance's return type
    // (`std::make_tuple`, `std::move`) and a class instance's members.
    const InstanceRegistry* registry = nullptr;
    int rewritten = 0;

    void visit(Node& n) {
        // Track the current scope across scope-introducing nodes.
        Scope* saved = current;
        if (Scope* inner = st.scope_for(&n)) {
            current = inner;
        }

        // Walk children with an index — splicing may invalidate
        // iterators and we want to re-examine inserted nodes for
        // nested rewrites.
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            Node& c = *n.children[i];
            if (c.kind == NodeKind::StructuredBindingDecl) {
                if (try_rewrite(n, i)) {
                    // `i` now indexes the first replacement node;
                    // descend into it (and the rest) on next iter.
                    continue;
                }
                sbd_left_in_place = true;
            }
            visit(*n.children[i]);
        }
        current = saved;
    }

    bool try_rewrite(Node& parent, std::size_t idx) {
        Node& sbd = *parent.children[idx];
        if (sbd.children.size() < 3) return false;
        const Node& bracket = *sbd.children[1];
        if (bracket.kind != NodeKind::BracketGroup) return false;
        const Node& init = *sbd.children[2];

        // Collect binding name NameRefs.
        std::vector<const Node*> names;
        for (const auto& c : bracket.children) {
            if (c && c->kind == NodeKind::NameRef) names.push_back(c.get());
        }
        if (names.empty()) return false;

        // Resolve init's type. Tuple-like decomposition only applies
        // to class types — built-in arrays go through the array path,
        // pointers / scalars aren't decomposable at all. Without a
        // type we can't tell which path applies, so we skip.
        NodePtr src_type = infer_type(init, st, current, registry);
        if (!src_type) return false;
        // #2588 — E is the initializer's type as `auto& e = init;` /
        // `auto e = init;` deduces it ([dcl.struct.bind]/1): a const
        // `std::tuple` (or a reference to one) is still a class source.
        // The trigger and the `get` lookup ask about the CLASS; the
        // source's cv reaches the elements of a REFERENCE binding
        // declaration only ([tuple.helper]: `tuple_element<I, const T>`
        // is `const tuple_element_t<I, T>`), a by-value `e` being a
        // non-const copy — the rule `compute_structured_binding_types`
        // applies to a member-wise source, through the same predicate.
        //
        // #2679 — E's cv is ALSO the declaration's own: `e` is declared
        // with the written decl-specifiers ([dcl.struct.bind]/1), so
        // `const auto& [k, v] = x;` has E = `const X` whatever the cv
        // of `x`, and `const auto [a, b] = x;` a const copy.
        const Node& type_spec = *sbd.children[0];
        const bool ref_binding = type_spec_has_reference(type_spec);
        const bool src_const =
            type_spec_has_cv(type_spec, KeywordId::Const)
            || (ref_binding
                && value_category::is_cv_qualified_type(
                       src_type.get(), KeywordId::Const, {}));
        const bool src_volatile =
            type_spec_has_cv(type_spec, KeywordId::Volatile)
            || (ref_binding
                && value_category::is_cv_qualified_type(
                       src_type.get(), KeywordId::Volatile, {}));
        while ((src_type->kind == NodeKind::ReferenceType
                || src_type->kind == NodeKind::QualifiedType)
               && src_type->children.size() == 1 && src_type->children[0]) {
            NodePtr inner = std::move(src_type->children[0]);
            src_type = std::move(inner);
        }

        // The standard's tuple-like trigger: a matching specialisation
        // of `std::tuple_size<T>` exists — the ONE predicate the
        // member-wise typer asks too (#2678).
        if (!is_tuple_like_binding_source(st, current, *src_type))
            return false;

        bool member_get = class_has_member_get(st, current, *src_type);
        std::vector<NodePtr> replacement =
            build_rewrite(st, current, sbd, names, member_get,
                          src_type.get(), src_const, src_volatile);
        if (replacement.empty()) return false;

        splice_at(parent, idx, std::move(replacement));
        ++rewritten;
        return true;
    }
};

}  // namespace

void desugar_tuple_like_bindings(SymbolTable& st, Node& root) {
    sb_counter = 0;
    Walker w{st, &st.root()};
    w.visit(root);
}

int desugar_tuple_like_bindings_late(SymbolTable& st, Node& tree,
                                     const InstanceRegistry* registry) {
    if (!sbd_left_in_place) return 0;
    // `sb_counter` is NOT reset: a late rewrite lands in a scope the
    // early pass may already have given a `__sb_tl_K`.
    Walker w{st, &st.root(), registry};
    w.visit(tree);
    return w.rewritten;
}

int desugar_tuple_like_bindings_late_all(SymbolTable& st, Node& root,
                                         const InstanceRegistry& registry) {
    int changed = desugar_tuple_like_bindings_late(st, root, &registry);
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        changed += desugar_tuple_like_bindings_late(st, *inst->tree, &registry);
    }
    return changed;
}
