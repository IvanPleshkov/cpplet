// Instances of templates: one instance (`materialize_one`) — the bindings that make none, dependent bases,
// specializations of members.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/apply_ctad.h"
#include "semantics/instantiate_internal.h"
#include "semantics/types_over_calls.h"

namespace instantiate_internal {
namespace {

// #1701 — see instantiate.h `EnclosingInstanceDepth` /
// `set_instantiation_depth_cap`; read by `materialize_one`.
thread_local int g_enclosing_instance_depth = 0;
thread_local int g_instantiation_depth_cap = 1024;
thread_local bool g_instantiation_depth_exceeded = false;

}  // namespace
}  // namespace instantiate_internal

void set_instantiation_depth_cap(int cap) {
    g_instantiation_depth_cap = cap > 0 ? cap : 1024;
    g_instantiation_depth_exceeded = false;
}

int instantiation_depth_cap() { return instantiate_internal::g_instantiation_depth_cap; }

bool instantiation_depth_exceeded() { return g_instantiation_depth_exceeded; }

int enclosing_instance_depth() { return g_enclosing_instance_depth; }

EnclosingInstanceDepth::EnclosingInstanceDepth(int depth)
    : prev_(g_enclosing_instance_depth) {
    if (depth > g_enclosing_instance_depth) g_enclosing_instance_depth = depth;
}

EnclosingInstanceDepth::~EnclosingInstanceDepth() {
    g_enclosing_instance_depth = prev_;
}

namespace instantiate_internal {

// #556 — explicit specializations of a SINGLE class-template member
// (`template <> int C<int>::f() { … }`). There is no `C<int>` ClassBody
// in the source for the merge pass to splice into, so the definitions
// are collected here (refreshed at the top of every `instantiate_all`
// round, since earlier rounds can rewrite the TU) and applied to each
// freshly substituted class tree in `materialize_one`, just before that
// tree reaches the scope builder — so the specialized body is scoped,
// resolved and lowered exactly like an in-class member of the instance.
thread_local std::vector<semantics::MemberSpecialization> g_member_specs;
// Whether any of them specialises a member variable template (#3337).
thread_local bool g_member_variable_specs = false;

namespace {

// The last name of a class name or a template-id's head.
std::string_view template_id_leaf_name(const Node& n) {
    const Node* h = &n;
    while (h && (h->kind == NodeKind::TemplateId
                 || h->kind == NodeKind::QualifiedName)
           && !h->children.empty()) {
        h = h->kind == NodeKind::TemplateId ? h->children.front().get()
                                            : h->children.back().get();
    }
    return h && h->kind == NodeKind::NameRef ? h->text : std::string_view{};
}

// Is the head of the template-id `tid` pinned to a template other than
// the one `template_decl` declares?
bool names_another_template(const Node& tid, const Node& template_decl,
                            const SymbolTable& st) {
    const Node* head = tid.kind == NodeKind::TemplateId && !tid.children.empty()
        ? tid.children[0].get() : nullptr;
    const Declaration* d = head ? head->resolved_decl : nullptr;
    if (!d && head && head->kind == NodeKind::QualifiedName
        && !head->children.empty() && head->children.back()) {
        d = head->children.back()->resolved_decl;
    }
    if (!d || !d->template_decl_node || d->specialization_of) return false;
    const Declaration* named = st.primary_for_template_decl(d->template_decl_node);
    const Declaration* own = st.primary_for_template_decl(&template_decl);
    return named && own && named != own && named->name == own->name;
}

// `c::`, for a qualifier `O<int>::M<char>` whose `O` is a template of the
// namespace `c`: the key of a member of an instance starts with it.
std::string namespace_of_qualifier(const Node& qualifier) {
    const Node* first = &qualifier;
    while ((first->kind == NodeKind::QualifiedName || first->kind == NodeKind::TemplateId)
           && !first->children.empty() && first->children[0]) {
        first = first->children[0].get();
    }
    std::string out;
    const Declaration* d = first->resolved_decl;
    if (!d || d->kind != DeclKind::Type) return out;
    for (const Scope* s = d->owning_scope; s && s->kind == ScopeKind::Namespace;
         s = s->parent) {
        if (s->name.empty()) return {};
        out.insert(0, "::");
        out.insert(0, std::string(s->name));
    }
    return out;
}

// An unqualified name in an explicit specialization of a member may be a member of the instance
// that the template does not have: one of a base, or of a partial specialization.
void unbind_unqualified_names(Node& n) {
    const Declaration* const d = n.resolved_decl;
    if (n.kind == NodeKind::NameRef && d && d->owning_scope
        && (d->owning_scope->kind == ScopeKind::Namespace || d->owning_scope->kind == ScopeKind::Global))
        n.resolved_decl = nullptr;
    // `n::x` names a member of `n` alone, `o.x` one of the class of `o`.
    const std::size_t last = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess
        ? 1 : n.children.size();
    for (std::size_t i = 0; i < last && i < n.children.size(); ++i)
        if (n.children[i]) unbind_unqualified_names(*n.children[i]);
}
// The names in the copy `n` of an explicit specialization of a member are looked up again, in the
// instance: they were bound to the members of the template and to the locals of the definition.
void bind_names_in_the_instance(Node& n, const InjectedClassNameMap& injected, SymbolTable& st) {
    SubstitutionResult own = substitute(n, SubstitutionMap{}, SubstitutionPackMap{}, injected, st.target_info());
    if (own.tree) n.children = std::move(own.tree->children);
    unbind_unqualified_names(n);
}

// Apply every collected specialization whose qualifier spells the same
// canonical name as this instance. Runs BEFORE `register_declaration`:
// splicing afterwards would leave the bodiless declaration's
// `Declaration` in the class scope alongside the new one.
// The instance is offered under two spellings because `materialize_one`
// may decorate its own: `bare` is what `spell_canonical` produced,
// `canonical` may carry the #357 namespace prefix. The qualifier in the
// source (`C<int>`) spells like the bare one — but so does the qualifier
// of another template of that name, so the bare match counts only for a
// class that is no member of another instance (`R<int>::In<char>` is not
// the `In<char>` of the global `In`), and not against the qualifier's pin.
void apply_member_specializations(SymbolTable& st,
                                  const Node& template_decl,
                                  bool member_of_instance,
                                  const std::string& canonical,
                                  const std::string& bare,
                                  const InjectedClassNameMap& injected,
                                  NodePtr& class_tree,
                                  std::vector<const Node*>& spliced) {
    if (g_member_specs.empty()) return;
    if (!class_tree || class_tree->kind != NodeKind::ClassDecl) return;
    const semantics::ParamTypeSpeller speller =
        [&st](const Node& type, std::string& out) {
            return spell_with_st(type, out, st);
        };
    for (const semantics::MemberSpecialization& ms : g_member_specs) {
        if (!ms.qualifier || !ms.def) continue;
        // #1228: an unspellable qualifier names no instance. It used to
        // spell as `<expr>`, which could match a filed `<expr>` key and
        // splice a specialization into an unrelated instance; declining
        // is the same answer the registry would give.
        auto names_instance = [&](const Node& qualifier) {
            std::string key;
            return spell_with_st(qualifier, key, st)
                   && (key == canonical
                       || (member_of_instance
                           && namespace_of_qualifier(qualifier) + key == canonical)
                       || (key == bare && !member_of_instance
                           && !names_another_template(qualifier,
                                                      template_decl, st)));
        };
        if (!names_instance(*ms.qualifier)) {
            // As the instance's key has it: `R<1 + 1>` is `R<2>`, and
            // `In<char>` is `In<char, 2>` for `class U, int N = 2`.
            const NodePtr valued = deep_copy(*ms.qualifier);
            const DefaultFillScratch scratch{valued.get()};
            const InstanceRegistry* reg = st.instance_registry();
            semantics::fold_template_arg_constants(*valued, st);
            fold_nttp_args_in_instance_body(*valued, st,
                                            reg ? reg->root_ast() : nullptr);
            const Node* declared = template_wrapped_decl(template_decl);
            if (declared && declared->kind == NodeKind::ClassDecl
                && !declared->children.empty() && declared->children[0]
                && template_id_leaf_name(*valued)
                       == template_id_leaf_name(*declared->children[0])) {
                SubstitutionMap fill_only;
                SubstitutionPackMap fill_only_packs;
                build_mapping(template_decl, *valued, fill_only,
                              fill_only_packs, st);
            }
            if (!names_instance(*valued)) continue;
        }
        if (ms.replaces_class) {
            NodePtr replacement = deep_copy(*ms.def);
            bind_names_in_the_instance(*replacement, injected, st);
            replacement->children[0] = std::move(class_tree->children[0]);
            class_tree = std::move(replacement);
            spliced.push_back(class_tree.get());
            continue;
        }

        if (Node* const sp =
                semantics::splice_member_specialization(*class_tree, *ms.def,
                                                        ms.member_template,
                                                        &speller)) {
            bind_names_in_the_instance(*sp, injected, st);
            sp->is_concrete_member_specialization = true;
            spliced.push_back(sp);
        }
    }
}

// Does a template argument in `n` spell a `decltype`?
bool has_decltype_template_argument(const Node& n, bool in_arguments) {
    if (in_arguments && n.kind == NodeKind::DecltypeExpr) return true;
    in_arguments = in_arguments || n.kind == NodeKind::TemplateArgList;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && has_decltype_template_argument(*c, in_arguments);
    });
}

// Does `n` name a local alias or constant, or something that is not bound?
bool names_something_local(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Declaration* const d = n.resolved_decl;
        if (!d) return true;
        return (d->kind == DeclKind::Variable || (d->ast_node && ast_helpers::alias_target_of(*d->ast_node)))
            && d->owning_scope && (d->owning_scope->kind == ScopeKind::Block || d->owning_scope->kind == ScopeKind::Function);
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_something_local(*c); });
}

// Is there an id of a variable template in `n`, outside the templates that it declares,
// with such a name in its arguments?
bool has_variable_template_id_over_local_names(const Node& n) {
    if (n.kind == NodeKind::TemplateDecl) return false;
    if (n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1]) {
        const Node* head = n.children[0].get();
        if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
            head = head->children.back().get();
        const Declaration* const d = head->resolved_decl;
        if (d && d->is_template && d->kind == DeclKind::Variable && names_something_local(*n.children[1])) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && has_variable_template_id_over_local_names(*c); });
}

// #854 — an instance KEY must not be PARTIALLY concrete. A
// SubstitutionMap whose VALUE mixes concrete structure with an
// unbound template parameter is a malformed mapping in exactly the
// sense `materialize_one` already contracts ("nullptr on
// mapping-malformed"): the canonical name it spells bakes an unbound
// parameter into the registry key, so the instance can never be found
// by any use site and is never superseded by the substituted twin.
//
// The shape that motivated the gate (whole-program, 191 TUs):
// `make_move_iterator(v.begin())`'s PRIMARY return type
// `move_iterator<Iter>` reached the picker before `Iter` was pinned,
// and the deduced binding `It -> move_iterator<Iter>` materialised
// `ChildList::insert<move_iterator<Iter>>`. That phantom's body
// re-resolved `data_.insert(pos, first, last)` against the WRONG
// `vector::insert` overload (the count one — `first` as `size_type
// n`, `&last` as `const T& x`), which made `vector<unique_ptr<Node>>`'s
// deleted copy-ctor reachable from main and fired a false
// "call to deleted constructor" through the #493 deferral machinery.
// Beyond the diagnostic the phantom is a miscompile risk: a call
// dispatched to it passes a pointer where a count is expected.
//
// SCOPE 1 — the mapping (the KEY) only. instantiate.cpp deliberately
// keeps instances whose BODIES still carry the primary's dependent
// spelling (see the class-scope-alias note above); this gate never
// looks at a body. `args_are_concrete` re-derives dependency from
// the live `resolved_decl` pin plus the leaf `is_dependent` flag
// (which `substitute` clears on every leaf it replaces), so a fully
// substituted argument passes even when the stale subtree flag says
// otherwise.
//
// SCOPE 2 — RETIRED by #1201. The gate used to let a "bare renaming"
// through (`U -> T`: a value that is nothing but ONE unbound
// parameter name, deducing a member template's parameter from the
// enclosing template's), on the argument that the resulting body is
// the primary's with one unbound name swapped for another, so nothing
// in it can mis-resolve that would not already mis-resolve in the
// primary. Its stated reason was that std leaned on those —
// `unique_ptr<T[]>`'s `~unique_ptr` binds `del_(ptr_)` to
// `default_delete::operator()<T>` and, at the time, no concrete twin
// was ever built for it (tests/unit/tree_interp/
// cb130_unique_ptr_array_form.in).
//
// That reason DIED with C-1a / C-2 (326b2f38, 7425e7b8): an instance
// now owns its own declarations and its grafted body requests the
// CONCRETE twin itself, so cb130 passes with the hatch gone (and
// tests/unit/instantiations/c4_array_deleter_concrete_twin (a
// miniature of cb130) pins the twin `Del<int[]>::operator()<int>` that
// it binds to, so
// a future loss is visible instead of hidden behind the hatch).
// Measured on the corpus with SCOPE 2 deleted: unit and the full std
// suite green, `[key-stat]` on the spellers probe 368 instances / 367
// keys -> 315 / 315, and the #1179 `dependent` bucket 35 -> 0 with
// `concrete` unchanged — every one of those 53 lost entries was a
// renaming decoy (`unique<FwdIt>`, `swap<T1>`, `sort<FwdIt>`,
// `reverse<ForwardIt>`, `__swap_fn::operator()<U>`, ...) whose body
// lowered with every type still dependent.
//
// So the rule is now the whole rule, with no hatch: a key that names
// an unbound parameter is not filed. What SCOPE 1 always caught — the
// MIXED spelling `move_iterator<Iter>`, `T*`, `Wrap<T*>`, concrete
// ENOUGH to drive overload resolution inside the substituted body and
// pick a candidate the real type never would — is the same defect one
// notch less visible.

// #1036 — the IDENTITY mapping (`T -> T`, `N -> N`, …: every parameter
// bound to a bare dependent name spelled EXACTLY like the parameter it
// binds) asks to materialise a copy of the primary template under the
// primary's own spelling (`array<T, N>`): the "instance" IS the
// primary, so it adds nothing a use site could ever want, and no object
// can have that type because the key names unbound parameters.
//
// #1201 asked whether the dependent rule (now hatchless) subsumes this
// one. IT DOES NOT, and the difference is the UNRESOLVED name.
// `args_are_concrete` reads a NameRef with no `resolved_decl` and no
// `is_dependent` flag as CONCRETE on purpose (a lambda closure type, an
// enum type, a nested class all reach it that way — eight tree_interp
// tests trap when they are refused, run/local/991-appendix.md §1),
// while `renames_itself` below accepts exactly that unpinned leaf. So
// an identity mapping over unpinned names — `array<remove_cv_t<T>, N>`
// reduced inside `to_array`'s own uninstantiated body — passes the
// dependent rule and is caught only here. Measured with SCOPE 2 gone:
// 643 `reject identity-key` lines survive on the unit corpus and 5 159
// on the full std suite, so this predicate is load-bearing and stays.
//
// What it costs is not neutral. The registry entry is collected by
// src/ir/lower_collect.cpp like any other instance and its member
// bodies are lowered, with every member type still dependent: `T
// elems[N]` becomes `(Field elems ?)` and each `elems[i]` becomes
// `Placeholder "subscript: base has no type: elems"`. On the
// whole-program ladder that single `std::array<T, N>` entry accounts
// for 11 `elems` + 17 `ambiguous or unresolved name: N` sites (see
// docs/design/consolidation/untyped.md, family C: the #854 gate is
// "one-sided — dependent bodies still reach IR").
//
// It stays a SILENT refusal, unlike the dependent rule's armed
// assertion: an identity request is raised off ordinary valid code
// (that `to_array` body) thousands of times per std-including TU, and
// nothing downstream loses anything by not getting a copy of the
// primary under the primary's own name.
bool mapping_is_identity(const SubstitutionMap& mapping,
                         const SubstitutionPackMap& pack_mapping) {
    if (mapping.empty() && pack_mapping.empty()) return false;
    auto renames_itself = [](std::string_view param, const Node& v) {
        if (v.kind != NodeKind::NameRef || v.text != param) return false;
        // A bare name spelled like the parameter is the identity only
        // while it does NOT name something else: `struct T {}; S<::T>`
        // spells the same key `S<T>` but is a real instantiation, so a
        // NameRef pinned to a non-`TemplateParam` Declaration is not an
        // identity. Unpinned / dependent leaves are — that is the shape
        // `array<remove_cv_t<T>, N>` reduces to inside `to_array`'s
        // own (uninstantiated) body.
        return !v.resolved_decl
            || v.resolved_decl->kind == DeclKind::TemplateParam;
    };
    for (const auto& kv : mapping) {
        if (!kv.second) return false;
        if (!renames_itself(kv.first, *kv.second)) return false;
    }
    for (const auto& kv : pack_mapping) {
        // A pack that expanded to itself is a single element spelled
        // like the pack; anything else (empty, several elements, a
        // concrete one) makes the request a real instantiation.
        if (kv.second.size() != 1) return false;
        const Node* elem = kv.second.front();
        if (!elem || !renames_itself(kv.first, *elem)) return false;
    }
    return true;
}

}  // namespace

// C-4 rule (a), the SPELLABILITY arm — asked ONLY about a NON-TYPE
// argument position (see the loop in `materialize_one`). An argument the
// canonical speller cannot spell has no value identity at all: the key it
// produces carries the literal `<expr>` placeholder, so EVERY request
// that fails to spell that position collapses onto ONE registry entry.
// The shape it is for is a non-type argument that never folded inside a
// PRIMARY: a deduction guide (`basic_fixed_string(const CharT (&)[N]) ->
// basic_fixed_string<CharT, N - 1>`, std/string:1445) does not fold into
// a declaration at all, so its `N - 1` reaches the gate as a live
// BinaryOp over names the resolver never pinned, `args_are_concrete`
// calls it CONCRETE (#1179's corrected comment) and the primary is
// materialised as `basic_fixed_string<CharT, <expr>>` — the decoy whose
// body requests `reverse_iterator<const CharT*>` and the two #991
// compound-assign Placeholders under it.
//
// THREE narrowings, each measured, each paid for by a suite:
//  * NOT #1179's "an unresolved NameRef reads dependent" any more:
//    that was true until #1192 pinned the three kinds that left
//    `resolved_decl` null on concrete argument names. The rule now
//    lives one function up, in `mapping_binds_unresolved_name`, and
//    this predicate keeps its own narrower job (an UNSPELLABLE
//    argument at a NON-TYPE position).
//  * NOT unspellability alone: the speller has real gaps (a char /
//    floating NTTP literal, a `decltype` argument) and refusing those
//    fails nttp_literal_template_arg_in_call and
//    decltype_template_arg_is_reduced.
//  * NOT type positions — the round-3 server gate's finding. A type
//    parameter deduced from `decltype(vis(v.__store_.head_))` is an
//    unspellable node over unpinned names, so asking this question about
//    `__variant_detail::vrun<V, R, Head, Tail...>`'s `R` refused the
//    whole variant `visit` chain and trapped tests/std/variant/
//    visit_basic. A TYPE argument's identity IS the type; only a NON-TYPE
//    argument must be a VALUE ([temp.type]/1) — the same rule (b)
//    enforces one function down, so both now live in one loop.
bool arg_has_no_identity(const Node& v, const target::TargetInfo& ti) {
    // A bare NAME always has an identity — its own spelling — even when
    // the resolver could not pin it and `canonical::spell` declines it.
    if (v.kind == NodeKind::NameRef || v.kind == NodeKind::QualifiedName) {
        return false;
    }
    std::string probe;
    if (canonical::spell(v, probe, ti)) return false;
    return !args_are_concrete_at(v, /*unresolved_is_concrete=*/false);
}

// C-4 rule (a) of docs/design/consolidation/instance-aliases.md, in
// its FULL form: an UNRESOLVED NameRef in a key is a refusal, never a
// filed key. #1179 found that `args_are_concrete`'s comment claimed the
// walk already read an unpinned name as dependent and the code did the
// opposite; C-4 decided the rule and #1192 made it reachable, by
// pinning the three CONCRETE declaration kinds phase 1 had been leaving
// unpinned (a lambda closure type, an enum type, a class whose name
// arrived through a base's constructor set). Split from
// `request_key_is_dependent` only so the DBG_CHAIN line can say which
// rule fired; the QualifiedName / MemberAccess / decltype-operand
// exemptions live in `args_are_concrete_at` and are measured there.
//
// It only ever sees names that already passed the DEPENDENT rule: a
// bare parameter name is refused at the request ROOT since #1201 (the
// SCOPE 2 hatch and its `is_bare_dependent_name` exemption are gone),
// so this arm is exactly "pinned nowhere", not "pinned to a parameter".
bool mapping_binds_unresolved_name(const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& pack_mapping) {
    auto bad = [](const Node& v) {
        return !args_are_concrete_at(v, /*unresolved_is_concrete=*/false);
    };
    for (const auto& kv : mapping) {
        if (kv.second && bad(*kv.second)) return true;
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && bad(*elem)) return true;
        }
    }
    return false;
}

namespace {

// C6 family A — the MIRROR of `request_needs_outer_instance` below,
// asked about the ARGUMENT instead of the template. A type declared in
// the body of a class-template PRIMARY (`chunk_view<V>::outer_iterator
// ::value_type`, std/ranges:1126) is a MEMBER OF THE CURRENT
// INSTANTIATION ([temp.dep.type]/1): it is a DIFFERENT class in every
// specialization of the enclosing template, and outside one it names no
// entity at all. Filing `view_interface<value_type>` therefore files a
// key that (a) no use site can ever find — every real use spells the
// class through its outer instance — and (b) COLLIDES: std/ranges has
// two unrelated `value_type`s under `lazy_split_view` and `chunk_view`,
// and both would land on that one key.
//
// This is the same decoy family #1201 retired at the request root, one
// step further out: #1201 refuses a key holding an unbound template
// PARAMETER, this refuses a key holding a type whose identity depends on
// one. The scope walk is `request_needs_outer_instance`'s, verbatim: a
// class scope directly under a TemplateParams wrapper is a primary, and
// an INSTANCE's class scope (`is_specialization`) is fine — a base
// `crtp_base<inner>` raised from inside `outer<int>` still files, which
// is what makes the shape work at all.
bool type_decl_is_member_of_primary_class_template(const Declaration& d) {
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (scope_pred::is_namespace_like(s)) return false;
        if (!scope_pred::is_class(s)) continue;
        if (s->owning_decl && s->owning_decl->is_specialization) return false;
        if (s->parent && scope_pred::is_template_params(s->parent)) return true;
    }
    return false;
}

// Does this argument NAME such a type? Only a BARE NameRef counts, with
// the same exemptions `args_are_concrete_at` measures for its own
// unpinned-name rule: a QualifiedName component (`Outer<int>::Inner` —
// the qualifier IS the outer identity, so the leaf pins to the primary's
// member and means the right thing), a MemberAccess member slot and a
// `decltype` operand are all positions phase 1 deliberately resolves
// elsewhere or not at all.
bool names_primary_member_type(const Node& n, bool qualified) {
    if (n.kind == NodeKind::NameRef) {
        if (qualified) return false;
        const Declaration* d = n.resolved_decl;
        if (!d) return false;
        // A class name is normally pinned to its `DeclKind::Type`
        // declaration. The ONE other pin that still means "this class"
        // is #1192's: unqualified lookup of a class's own name from
        // inside its body reaches the CONSTRUCTOR set first, so
        // `struct value_type : view_interface<value_type>` pins the
        // argument to the ctor. That pin is why only the ctor-carrying
        // one of std/ranges' two `value_type`s was ever filed (the
        // other left the name unresolved and #1192's rule refused it
        // already) — reading it as the class is what makes this rule
        // see the same set of arguments in both shapes.
        //
        // `DeclKind::Type` also covers a class-scope TYPEDEF / alias,
        // and those must NOT be read as "a class of the current
        // instantiation": `substitute`'s CB-75 rule deliberately drops
        // an alias pin back onto the PRIMARY's class-body declaration
        // (#1067), so inside `vector<int>` the argument of
        // `reverse_iterator<iterator>` is still pinned at
        // `vector<T>`'s `using iterator = pointer;` — a live instance
        // this rule would otherwise refuse. Only a CLASS or an ENUM
        // declared there is the entity this rule is about.
        const bool names_a_class =
            (d->kind == DeclKind::Type && d->ast_node
             && (d->ast_node->kind == NodeKind::ClassDecl
                 || d->ast_node->kind == NodeKind::EnumDecl))
            || (d->kind == DeclKind::Function && d->ast_node
                && d->ast_node->kind == NodeKind::CtorDef);
        return names_a_class
            && type_decl_is_member_of_primary_class_template(*d);
    }
    const bool q = qualified
                || n.kind == NodeKind::QualifiedName
                || n.kind == NodeKind::MemberAccess
                || n.kind == NodeKind::DecltypeExpr;
    for (const auto& c : n.children) {
        if (c && names_primary_member_type(*c, q)) return true;
    }
    return false;
}

bool mapping_binds_primary_member_type(
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping) {
    for (const auto& kv : mapping) {
        if (kv.second && names_primary_member_type(*kv.second, false)) {
            return true;
        }
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && names_primary_member_type(*elem, false)) return true;
        }
    }
    return false;
}

// #3189 — is `s` in the body of a LambdaExpr, or in an instance over a type of one?
// The program runs the copy of that body in the closure's `operator()`, whose classes
// are other declarations: nothing lowered uses `Box<Cand>` over the class of this one,
// and it has no IR type (`Instance::superseded_closure_decoy`).
bool in_body_of_lambda_expression(const Scope* s, const InstanceRegistry& registry) {
    for (; s && !scope_pred::is_namespace_like(s); s = s->parent) {
        if (s->kind == ScopeKind::Function && s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr) return true;
        const Instance* const around = s->kind == ScopeKind::Class && s->owning_decl
            && s->owning_decl->is_specialization ? registry.find(s->owning_decl->name) : nullptr;
        if (around && around->decl == s->owning_decl && around->superseded_closure_decoy) return true;
    }
    return false;
}

bool names_type_of_lambda_expression(const Node& n, const InstanceRegistry& registry, int hops = 0) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    if (d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias)) {
        // `using X = T*;` in the body is no type of its own: `Box<X>` is the `Box<int*>` of the program.
        const Node* const target = d->ast_node && hops < 8 ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target ? names_type_of_lambda_expression(*target, registry, hops + 1)
                   : in_body_of_lambda_expression(d->owning_scope, registry)) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_type_of_lambda_expression(*c, registry, hops); });
}

bool mapping_binds_type_of_lambda_expression(const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
                                             const InstanceRegistry& registry) {
    const auto names = [&](const Node* arg) { return arg && names_type_of_lambda_expression(*arg, registry); };
    return std::any_of(mapping.begin(), mapping.end(), [&](const auto& kv) { return names(kv.second); })
        || std::any_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& kv) {
               return std::any_of(kv.second.begin(), kv.second.end(), names); });
}

}  // namespace

// F5 / C-4 rule (a). True when `template_decl` is declared inside the
// body of a CLASS TEMPLATE (its enclosing class scope sits under a
// template-parameter scope) and that enclosing class is a PRIMARY, not
// an instance. A request for such a template carries its identity in
// the outer instance, so materialising it with none produces a key
// with no owner at all.
bool request_needs_outer_instance(const Node& template_decl,
                                  const SymbolTable& st) {
    const Scope* sc = st.scope_for(&template_decl);
    for (; sc; sc = sc->parent) {
        if (!scope_pred::is_class(sc)) continue;
        // An INSTANCE's class scope is fine — CB-206's local-template
        // swap hands those out and their bodies are already
        // substituted; only a primary's body has no owner to name.
        if (sc->owning_decl && sc->owning_decl->is_specialization) {
            return false;
        }
        if (sc->parent && scope_pred::is_template_params(sc->parent)) {
            return true;
        }
    }
    return false;
}

namespace {

// #1940 — [temp.dep]/3: "In the definition of a class or class
// template, the scope of a dependent base class is not examined during
// unqualified name lookup". Substitution makes every base concrete
// (`B<T>` -> `B<int>`, `Bs...` -> `B<int>, E`), so the fact lives only
// on the PATTERN; this records it per instance BaseSpec node in
// `SymbolTable::mark_dependent_base_spec`, read by the lowerer into
// `ir::Class::base_is_dependent`.
//
// Pairing: the pattern's base-specifiers are taken BEFORE pack
// expansion. A `PackExpansion` of a base (`Bs...`) is dependent by
// definition — every instance base it produced is marked. Ordinary
// pattern bases pair one for one with the instance's from the front
// (before the first pack) and from the back (after the last); the
// instance bases between the first and the last pack came from the
// pack(s) or from an ordinary base BETWEEN two packs, whose exact
// position cannot be recovered, so they are all marked (one-sided:
// "dependent" makes unqualified lookup skip that base — what clang
// does for a dependent base — while a missed mark would bind the
// base's member silently). A count that cannot fit leaves nothing
// recorded (the old lookup-everything behaviour).
//
// Member classes (`template<class T> struct O { struct D : B<T> … }`)
// are part of the enclosing instance's tree: each nested ClassDecl of
// the instance body is paired with the pattern's nested ClassDecl of
// the same name and recorded by the same rule, recursively.
static void record_dependent_base_specs(const Node& pat_cls,
                                        const Node& ins_cls,
                                        SymbolTable& st) {
    struct PatBase { const Node* spec; bool pack; };
    std::vector<PatBase> pat;
    std::vector<const Node*> ins;
    auto collect_pat = [&](const Node& c) {
        if (c.kind == NodeKind::BaseSpec) {
            pat.push_back({&c, false});
        } else if (c.kind == NodeKind::PackExpansion) {
            pat.push_back({&c, true});
        }
    };
    for (const auto& c : pat_cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) if (b) collect_pat(*b);
        } else if (c->kind == NodeKind::BaseSpec) {
            collect_pat(*c);
        }
    }
    auto collect_ins = [&](const Node& c) {
        if (c.kind == NodeKind::BaseSpec) ins.push_back(&c);
    };
    for (const auto& c : ins_cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) if (b) collect_ins(*b);
        } else if (c->kind == NodeKind::BaseSpec) {
            collect_ins(*c);
        }
    }
    auto dependent = [](const PatBase& p) {
        return p.pack || tree_has_dependent_name_ref(*p.spec);
    };
    std::size_t first_pack = pat.size(), last_pack = pat.size();
    for (std::size_t i = 0; i < pat.size(); ++i) {
        if (!pat[i].pack) continue;
        if (first_pack == pat.size()) first_pack = i;
        last_pack = i;
    }
    if (first_pack == pat.size()) {
        if (pat.size() == ins.size()) {
            for (std::size_t i = 0; i < pat.size(); ++i) {
                if (dependent(pat[i])) st.mark_dependent_base_spec(ins[i]);
            }
        }
    } else {
        const std::size_t lead = first_pack;
        const std::size_t trail = pat.size() - 1 - last_pack;
        if (lead + trail <= ins.size()) {
            for (std::size_t i = 0; i < lead; ++i) {
                if (dependent(pat[i])) st.mark_dependent_base_spec(ins[i]);
            }
            for (std::size_t j = 0; j < trail; ++j) {
                if (dependent(pat[pat.size() - 1 - j])) {
                    st.mark_dependent_base_spec(ins[ins.size() - 1 - j]);
                }
            }
            for (std::size_t i = lead; i < ins.size() - trail; ++i) {
                st.mark_dependent_base_spec(ins[i]);
            }
        }
    }
    // Nested member classes, paired by name.
    auto body_of = [](const Node& cls) -> const Node* {
        for (const auto& c : cls.children) {
            if (c && c->kind == NodeKind::ClassBody) return c.get();
        }
        return nullptr;
    };
    auto class_name = [](const Node& cls) -> std::string_view {
        if (!cls.children.empty() && cls.children[0]
            && cls.children[0]->kind == NodeKind::NameRef) {
            return cls.children[0]->text;
        }
        return {};
    };
    auto nested = [](const Node& body) {
        std::vector<const Node*> out;
        for (const auto& m : body.children) {
            if (!m) continue;
            if (m->kind == NodeKind::ClassDecl) {
                out.push_back(m.get());
            } else if (m->kind == NodeKind::DeclModifierList) {
                for (const auto& mc : m->children) {
                    if (mc && mc->kind == NodeKind::ClassDecl) {
                        out.push_back(mc.get());
                    }
                }
            }
        }
        return out;
    };
    const Node* pb = body_of(pat_cls);
    const Node* ib = body_of(ins_cls);
    if (!pb || !ib) return;
    const auto pn = nested(*pb);
    const auto in = nested(*ib);
    for (const Node* pc : pn) {
        const std::string_view name = class_name(*pc);
        if (name.empty()) continue;
        const Node* match = nullptr;
        bool unique = true;
        for (const Node* ic : in) {
            if (class_name(*ic) != name) continue;
            if (match) { unique = false; break; }
            match = ic;
        }
        if (match && unique) record_dependent_base_specs(*pc, *match, st);
    }
}

}  // namespace

// #3002 #2918 — the request loops' progress-gated wait for a
// specialisation pick that rests on an UNDECIDED constraint
// (`SpecMatch::constraint_undecided`): a loop that can still retry the
// request later points this at its flag for ONE `materialize_one`
// call, which takes it at entry (so a nested materialisation never
// sees it) and, when its pick guessed, sets the flag and files
// nothing. The loop pushes the request to the back of the queue, so
// the classes the atom needs complete — `Box<int>` for `sizeof(T) > 4`,
// the `UP<int>` subobject of the class a trait asks about, both
// requested by the same scan — are materialised first, as
// [temp.inst]/2 instantiates them when the constraint is checked.
// No caller set → the pick is kept, as before (fail-open).
bool* g_spec_pick_wait_out = nullptr;
// The last try of the pass: set when the constraint has asked for a class that the next round makes.
bool* g_spec_pick_asks_out = nullptr;
// Has the pass made an instance, so that another one follows? Then the pick also waits where the undecided
// constraint leaves several specialisations: the primary template, which they would give, is right for none of them.
bool g_spec_pick_pass_follows = false;
ArgumentWait* g_argument_wait = nullptr;

namespace {

// Does an expansion in the member template `member`, or in the member of a member class
// template with the parameters `of_class`, run over a pack of its own and over a function
// parameter pack that `packs` has beside `outer`, as `f(a, x)...`?
static bool expands_with_own_pack(const Node& member, const Node* of_class, const SubstitutionPackMap& packs,
                                  const SubstitutionPackMap& outer) {
    std::unordered_set<std::string_view> own;
    const std::function<void(const Node&)> collect = [&](const Node& n) {
        if (n.is_pack && (n.kind == NodeKind::ParamDecl || n.kind == NodeKind::TemplateTypeParam
                          || n.kind == NodeKind::TemplateNonTypeParam
                          || n.kind == NodeKind::TemplateTemplateParam))
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::NameRef) own.insert(c->text);
        for (const auto& c : n.children)
            if (c) collect(*c);
    };
    collect(member);
    if (of_class) collect(*of_class);
    const std::function<bool(const Node&, bool, std::string_view&)> names =
        [&](const Node& n, bool of_outer, std::string_view& other) {
            if (n.kind == NodeKind::NameRef && n.text != other
                && (of_outer ? packs.count(n.text) && !outer.count(n.text) : own.count(n.text) != 0)) {
                other = n.text;
                return true;
            }
            return std::any_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && names(*c, of_outer, other); });
        };
    const std::function<bool(const Node&)> mixed = [&](const Node& n) {
        std::string_view name;
        if ((n.kind == NodeKind::PackExpansion || n.kind == NodeKind::FoldExpr)
            && names(n, true, name) && names(n, false, name)) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && mixed(*c); });
    };
    return mixed(member);
}

}  // namespace

namespace {

// Has the class `cls`, or a base of it, a base `traits_found<It>` that is not made yet?
bool has_base_not_made_yet(const Declaration& cls, SymbolTable& st, int depth = 0) {
    if (!cls.ast_node || depth > 16) return false;
    const auto not_made = [&](const Node* spec) {
        const Node* const base = spec && spec->kind == NodeKind::BaseSpec && !spec->children.empty() ? spec->children[0].get() : nullptr;
        if (!base || base->kind != NodeKind::TemplateId || !args_are_concrete(*base) || template_id_names_alias_template(*base)) return false;
        const Declaration* const primary = base->children[0] ? class_template_primary(*base->children[0]) : nullptr;
        if (!primary) return false;
        const Declaration* const made = class_template_instance_decl(*base, primary);
        return !made || has_base_not_made_yet(*made, st, depth + 1);
    };
    for (const NodePtr& c : cls.ast_node->children) {
        if (not_made(c.get())) return true;
        if (!c || c->kind != NodeKind::BaseSpecList) continue;
        for (const NodePtr& spec : c->children) if (not_made(spec.get())) return true;
    }
    return false;
}

}  // namespace

}  // namespace instantiate_internal

bool member_of_base_not_made_yet(const Node& n, SymbolTable& st) {
    const Node* const owner = n.children.size() < 2 ? nullptr : n.children[n.children.size() - 2].get();
    const Node* const leaf = n.children.empty() ? nullptr : n.children.back().get();
    if (!owner || owner->kind != NodeKind::TemplateId || !leaf || leaf->kind != NodeKind::NameRef || leaf->resolved_decl
        || n.resolved_decl || instantiate_internal::try_reduce_qname_member(n, st)) return false;
    const Declaration* const primary = owner->children[0] ? class_template_primary(*owner->children[0]) : nullptr;
    const Declaration* const cls = primary ? class_template_instance_decl(*owner, primary) : nullptr;
    return cls && !cls->is_template && instantiate_internal::has_base_not_made_yet(*cls, st);
}

bool holds_member_type_of_class_to_be_made(const Node& n, SymbolTable& st, int depth) {
    if (depth > 8) return false;
    if (n.kind == NodeKind::NameRef) {
        const Declaration* const d = n.resolved_decl;
        const Node* const target = d && d->ast_node && !d->is_template && !n.is_dependent ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && holds_member_type_of_class_to_be_made(*target, st, depth + 1);
    }
    if (n.kind == NodeKind::QualifiedName && n.children.size() > 1 && !n.resolved_decl && !n.children.back()->resolved_decl
        && n.children.back()->kind == NodeKind::NameRef
        && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
               return c && (c->kind == NodeKind::TemplateId || c->kind == NodeKind::DecltypeExpr); })
        && args_are_concrete(n) && !instantiate_internal::names_member_class(n)) {
        if (const NodePtr type = instantiate_internal::try_reduce_qname_member(n, st))
            return holds_member_type_of_class_to_be_made(*type, st, depth + 1);
        return !instantiate_internal::names_type_of_instance(n, st);
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && holds_member_type_of_class_to_be_made(*c, st, depth); });
}

namespace instantiate_internal {

// Does `n` name a type that a later round knows? An id of an alias template that cannot be replaced by its
// type yet; `Diff<It>::type` while the specialization of `Diff` waits for the members of `It`: that class
// is asked for.
bool holds_type_not_known_yet(const Node& n, SymbolTable& st, int depth) {
    if (depth > 8) return false;
    // `tuple<difference_type, int&>`: the key has what the member alias stands for.
    if (n.kind == NodeKind::NameRef) {
        const Declaration* const d = n.resolved_decl;
        const Node* const target = d && d->ast_node && !d->is_template && !n.is_dependent
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && holds_type_not_known_yet(*target, st, depth + 1);
    }
    if (n.kind == NodeKind::TemplateId && template_id_names_alias_template(n) && args_are_concrete(n)) {
        const NodePtr type = try_reduce_alias_template_id(n, st);
        return !type || subtree_has_decltype(*type) || holds_type_not_known_yet(*type, st, depth + 1);
    }
    // `Mk<2>::type::cat<L>::type`, where `Mk<2>::type` is an alias of a class that has the template `cat`.
    if (n.kind == NodeKind::QualifiedName && n.children.size() == 2 && n.children[0]->kind == NodeKind::TemplateId
        && !n.children[0]->children.empty() && n.children[0]->children[0]->kind == NodeKind::QualifiedName
        && n.children[0]->children[0]->children.size() > 2 && args_are_concrete(n)) {
        const NodePtr named = deep_copy(n);
        Node& path = *named->children[0]->children[0];
        if (!name_the_owner(path, st)) return true;
        if (path.children.size() < n.children[0]->children[0]->children.size())
            return holds_type_not_known_yet(*named, st, depth + 1);
    }
    if (n.kind == NodeKind::QualifiedName && args_are_concrete(n) && qualified_name_head_unmaterialized(n, st, nullptr)
        && !names_member_class(n)) {
        if (const NodePtr type = try_reduce_qname_member(n, st)) return holds_type_not_known_yet(*type, st, depth + 1);
        if (request_class_instance(*n.children[n.children.size() - 2], st)) return true;
    } else if (n.kind == NodeKind::QualifiedName && args_are_concrete(n) && member_of_base_not_made_yet(n, st)) {
        return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && holds_type_not_known_yet(*c, st, depth); });
}

namespace {

// `template <> int f(char*, int n) {…}` cannot say it ([temp.expl.spec]), but `n` has the default
// argument that `template <class T> int f(T*, int n = 4)` gives it.
void take_default_arguments(Node& specialisation, const Node& primary, const SubstitutionMap& mapping,
                            const SubstitutionPackMap& packs, const target::TargetInfo& ti) {
    const auto parameters = [](const Node& fn) -> const Node* {
        const bool named_first = fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl;
        if (!named_first && fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) return nullptr;
        const std::size_t at = named_first ? 1 : 2;
        return fn.children.size() > at && fn.children[at] && fn.children[at]->kind == NodeKind::ParamList
            ? fn.children[at].get() : nullptr;
    };
    const Node* const from = parameters(primary);
    Node* const to = const_cast<Node*>(parameters(specialisation));
    if (!from || !to) return;
    for (std::size_t i = 0; i < from->children.size() && i < to->children.size(); ++i) {
        const Node* const given = from->children[i].get();
        Node* const param = to->children[i].get();
        if (!given || !param || given->is_pack) return;
        if (given->children.size() < 3 || !given->children[2] || param->children.size() > 2) continue;
        NodePtr value = fill_default_arg(*given->children[2], mapping, &packs, *given->children[2], ti);
        if (!value) continue;
        if (param->children.size() == 1) {   // unnamed
            param->children.push_back(std::make_unique<Node>());
            param->children.back()->kind = NodeKind::NameRef;
        }
        param->children.push_back(std::move(value));
    }
}

}  // namespace

thread_local int g_layout_instances_deep = 0;

namespace {

// `Mat<int>::Row` for the argument `Row` of `Mat<Row>`, written in `Mat<int>`: in the instance `Row` is a class of its
// own. Null for a name that the class template `into` does not declare.
NodePtr path_of_hidden_class(const Node& name, const Node& into, SymbolTable& st) {
    const Declaration* const cls = name.resolved_decl;
    const Node* const wrapped = template_wrapped_decl(into);
    const Scope* const members = wrapped && wrapped->kind == NodeKind::ClassDecl ? st.scope_for(wrapped) : nullptr;
    if (!members || !members->find_direct(name.text) || !cls || cls->kind != DeclKind::Type || cls->is_template) return nullptr;
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = name.start_loc;
    path->end_loc = name.end_loc;
    path->resolved_decl = name.resolved_decl;
    path->children.push_back(deep_copy(name));
    bool of_instance = false;
    for (const Scope* in = cls->owning_scope; in && in->kind == ScopeKind::Class && in->owning_decl; in = in->owning_decl->owning_scope) {
        path->children.insert(path->children.begin(), named_class(*in->owning_decl, name));
        of_instance = of_instance || path->children.front()->kind == NodeKind::TemplateId;
    }
    return of_instance ? std::move(path) : nullptr;
}

// The instances whose bodies are written now, the innermost last.
class InstanceBeingMade {
public:
    InstanceBeingMade(const Node& of, const std::string& key) { active().emplace_back(&of, key); }
    ~InstanceBeingMade() { active().pop_back(); }
    InstanceBeingMade(const InstanceBeingMade&) = delete;
    InstanceBeingMade& operator=(const InstanceBeingMade&) = delete;
    static bool has(const Node& of, const std::string& key) {
        return std::any_of(active().begin(), active().end(),
                           [&](const auto& a) { return a.first == &of && a.second == key; });
    }

private:
    static std::vector<std::pair<const Node*, std::string>>& active() {
        static thread_local std::vector<std::pair<const Node*, std::string>> list;
        return list;
    }
};

// Does the template belong to one translation unit: a `static` function, a member of an unnamed
// namespace or of a class there, the call operator of a closure?
static bool of_one_unit(const Declaration* d) {
    while (d && d->tu_local_index == 0) {
        const Scope* home = d->owning_scope;
        while (home && home->kind == ScopeKind::TemplateParams) home = home->parent;
        if (!home || home->kind != ScopeKind::Class) return false;
        if (home->lambda_enclosing) return true;
        d = home->owning_decl;
    }
    return d != nullptr;
}

}  // namespace

// `Row<Base*>` in a class template with `using Base = int;`: nobody outside of the template finds `Base`, neither does a
// member of `Row<int*>`. The arguments of an instance with such names replaced by what they mean.
class ArgumentsSpelledOut {
public:
    ArgumentsSpelledOut(const SubstitutionMap& mapping, const SubstitutionPackMap& packs) {
        const auto is_open = [](const auto& m) { return std::any_of(m.begin(), m.end(), [](const auto& e) { return names_alias(e.second); }); };
        if (!(any_ = is_open(mapping) || is_open(packs))) return;
        for (const auto& [name, arg] : mapping) mapping_[name] = spelled(arg);
        for (const auto& [name, args] : packs)
            for (const Node* const arg : args) packs_[name].push_back(spelled(arg));
        for (const auto& [name, args] : packs) packs_[name];
    }
    const SubstitutionMap& mapping(const SubstitutionMap& written) const { return any_ ? mapping_ : written; }
    const SubstitutionPackMap& packs(const SubstitutionPackMap& written) const { return any_ ? packs_ : written; }

private:
    static const Node* meaning(const Node& n) {
        const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
        const Node* const target = d && !d->is_template && !d->is_dependent && d->ast_node && scope_inside_template(d->owning_scope)
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && target != &n && !tree_has_dependent_name_ref(*target) && !names_own_template(*target) ? target : nullptr;
    }
    // `using self = U;` in `U`: which instance that is, only the place of the alias tells.
    static bool names_own_template(const Node& n) {
        if (n.kind == NodeKind::TemplateId) return n.children.size() > 1 && n.children[1] && names_own_template(*n.children[1]);
        if (n.kind == NodeKind::NameRef) return n.resolved_decl && n.resolved_decl->is_template;
        return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && names_own_template(*c); });
    }
    static bool names_alias(const Node* n) {
        return n && (meaning(*n) || std::any_of(n->children.begin(), n->children.end(), [](const NodePtr& c) { return names_alias(c.get()); }));
    }
    static bool names_alias(const std::vector<const Node*>& args) {
        return std::any_of(args.begin(), args.end(), [](const Node* n) { return names_alias(n); });
    }
    static void spell_out(NodePtr& n) {
        for (int hop = 0; hop < kArgReductionBackstop; ++hop) {
            const Node* const target = n ? meaning(*n) : nullptr;
            if (!target) break;
            n = deep_copy(*target);
        }
        if (n)
            for (NodePtr& c : n->children) spell_out(c);
    }
    const Node* spelled(const Node* arg) {
        if (!names_alias(arg)) return arg;
        held_.push_back(deep_copy(*arg));
        spell_out(held_.back());
        return held_.back().get();
    }

    bool any_ = false;
    SubstitutionMap mapping_;
    SubstitutionPackMap packs_;
    std::vector<NodePtr> held_;
};

// Single-instance materialisation: substitute, register, alias. Does
// NOT scan the new instance body for nested instantiations — that's
// the caller's job. Returns the materialised Instance (which the
// caller can inspect for pruning / Declaration / tree), or nullptr
// on depth-overflow / mapping-malformed / cache-hit-not-real-decl.
Instance* materialize_one(const Node& template_decl,
                          const SubstitutionMap& written_mapping,
                          const SubstitutionPackMap& written_packs,
                          SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          int depth,
                          int max_depth,
                          const Declaration* outer_class_inst,
                          bool find_only) {
    const ArgumentsSpelledOut spelled_out(written_mapping, written_packs);
    const SubstitutionMap& mapping = spelled_out.mapping(written_mapping);
    const SubstitutionPackMap& pack_mapping = spelled_out.packs(written_packs);
    bool* const spec_pick_wait = g_spec_pick_wait_out;   // #3002
    bool* const spec_pick_asks = g_spec_pick_asks_out;
    const bool pass_follows = g_spec_pick_pass_follows;
    g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
    g_spec_pick_pass_follows = false;
    ArgumentWait* const argument_wait = std::exchange(g_argument_wait, nullptr);
    // #1701 — a request raised while resolving an instance BODY is one
    // level deeper than that instance, whatever depth the raising site
    // passed (the overload picker passes the default 1), and the cap is
    // the run's `--max-instantiation-depth`, not the parameter default.
    // Without both, a body that names itself at `N + 1` filed every
    // `f<k>` at depth 1 and the registry walk never ended.
    depth = std::max(depth, g_enclosing_instance_depth + 1);
    max_depth = std::min(max_depth, g_instantiation_depth_cap);
    if (depth > max_depth) {
        if (g_enclosing_instance_depth > 0) g_instantiation_depth_exceeded = true;
        diagnostics.error({},
            "instantiation depth exceeded (max=" + std::to_string(max_depth)
            + "); aborting expansion of further requests in this chain");
        return nullptr;
    }
    if (template_decl.children.size() < 2) return nullptr;
    // #854 — mapping-malformed: a still-dependent argument in the KEY.
    // Since #1201 this is an ASSERTION, not a filter: `request_key_is_
    // dependent` is asked at every site that RAISES a request, so a
    // `true` here means a raising site skipped the question. Reported
    // through the same channel as the #298 / #316 parser fatals — "the
    // tree is unfinished", never "your code is wrong" — and, like
    // them, it stops the pipeline at the next segment gate instead of
    // filing a phantom the registry can never serve.
    const bool reject_dependent =
        request_key_is_dependent(mapping, pack_mapping);
    // C-4 rule (a), FULL form (#1192): a key is never filed holding an
    // UNRESOLVED NameRef. Measured separately from `reject_dependent`
    // only so `CPPLET_DBG_CHAIN` can name which rule fired; unlike it,
    // this one stays a SILENT refusal (the name has no identity to
    // have — #1194's cross-TU `using QT` conflict — so the request is
    // not a compiler invariant violation).
    const bool reject_unresolved =
        !reject_dependent
        && mapping_binds_unresolved_name(mapping, pack_mapping);
    // C6 family A — a key holding a type declared in a class-template
    // PRIMARY body. SILENT like `reject_unresolved` and for the same
    // reason: the name has no identity OF ITS OWN to file under, and the
    // request is a scan artefact (the root scan queues a base-spec
    // `view_interface<value_type>` it meets inside a primary), never a
    // compiler invariant violation.
    const bool reject_primary_member =
        !reject_dependent && !reject_unresolved
        && mapping_binds_primary_member_type(mapping, pack_mapping);
    // #1036 — the degenerate member of SCOPE 2, rejected too.
    const bool reject_identity =
        !reject_dependent && !reject_unresolved && !reject_primary_member
        && mapping_is_identity(mapping, pack_mapping);
    // C-4 rule (b) — a key is NEVER filed holding a NameRef that
    // denotes a per-instance OBJECT. [temp.type]/1 says two template-
    // ids name the same entity iff their non-type arguments have
    // identical VALUES, so an integral non-type argument still spelled
    // as the NAME of a constant object means C-3b's fold could not
    // produce that value — and filing it gives EVERY instance the same
    // key. `Box<int>` and `Box<char>` then share one `Arr<n>` and the
    // second silently runs the first's body with the first's size
    // (#1189: `static constexpr int n = f(sizeof(T));` for a constexpr
    // `f`, and `Other<T>::n + 1`; #1187 was the enumerator flavour,
    // which the fold now handles). The shapes the folder CAN reach —
    // a named constant object, `sizeof`, a cast to an integral type
    // around either, an enumerator's own initialiser — are folded one
    // layer up in `fold_template_arg_constants` before the request
    // gets here, so reaching this point means the value is genuinely
    // out of the folder's reach and a silent wrong answer is the only
    // alternative. Restricted to parameters declared with a BUILTIN
    // integral type: a reference / pointer NTTP (`Ref<slot>`,
    // `Ptr<&slot>`) legitimately names the object itself.
    std::string bad_arg, bad_param;
    bool reject_no_identity = false;
    if (!reject_dependent) {
        const Node& tparams = *template_decl.children[0];
        if (tparams.kind == NodeKind::TemplateParamList) {
            for (const auto& p : tparams.children) {
                if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
                if (p->children.size() < 2 || !p->children[0]
                    || !p->children[1]) {
                    continue;
                }
                auto it = mapping.find(p->children[1]->text);
                if (it == mapping.end() || !it->second) continue;
                const Node& v = *it->second;
                if (v.kind != NodeKind::NameRef
                    && v.kind != NodeKind::QualifiedName) {
                    // C-4 rule (a) at a NON-TYPE position: an unspellable
                    // expression over names with no identity. Asked for
                    // EVERY non-type parameter, whatever its declared
                    // type is spelled as — `basic_fixed_string<class
                    // CharT, size_t N>`'s `N` is an ALIAS, not a
                    // BuiltinType, and it is the #991 decoy.
                    if (arg_has_no_identity(v, st.target_info())) {
                        // SILENT, unlike rule (b) below: this request was
                        // raised off a PRIMARY that the scan should never
                        // have treated as concrete, and the program that
                        // contains it is perfectly valid — a bare
                        // `#include <array>` reaches it through
                        // std/string's deduction guide. Refusing it
                        // loudly rejects the translation unit.
                        reject_no_identity = true;
                        break;
                    }
                    continue;
                }
                // Rule (b) below is about an integral VALUE the fold
                // should have produced, so it keeps the builtin-type
                // requirement rule (a) does not need: a reference /
                // pointer NTTP legitimately names its object.
                const Node* ty = p->children[0].get();
                for (int hop = 0; ty && hop < 64; ++hop) {
                    ty = ast_helpers::peel_cv(ty);
                    const Node* const next = value_category::alias_hop_through_pin(ty);
                    if (!next) break;   // `std::size_t N`
                    ty = next;
                }
                if (!ty || ty->kind != NodeKind::BuiltinType) continue;
                const Declaration* d = v.resolved_decl;
                if (!d && !v.children.empty() && v.children.back()) {
                    d = v.children.back()->resolved_decl;
                }
                if (!d) continue;
                if (d->kind != DeclKind::Variable
                    && d->kind != DeclKind::Enumerator) {
                    continue;
                }
                // PER-INSTANCE only. A namespace- or block-scope
                // constant names ONE value for the whole program, so a
                // key holding its name collides with nothing, and the
                // BACKEND folder (`fold_template_arg_constants_with_
                // backend`, a later pass than this one) still turns
                // `const int a2 = twice(3);` into a literal —
                // tests/unit/tree_interp/nttp_const_constexpr_
                // initializer_folds is exactly that and must keep
                // passing. Only a class-scope member of a TEMPLATE has
                // a different value per instance, which is what makes
                // the shared name wrong rather than merely ugly.
                const Scope* home = d->owning_scope;
                if (!home || !scope_pred::is_class(home)) continue;
                const bool per_instance =
                    scope_inside_template(home)
                    || (home->owning_decl
                        && home->owning_decl->is_specialization);
                if (!per_instance) continue;
                if (std::string value; canonical::spell_nttp_argument(v, *p, value, st.target_info())) continue;
                bad_param.assign(p->children[1]->text);
                std::string spelled;
                if (!canonical::spell(v, spelled, st.target_info())) spelled = "<unspellable>";
                bad_arg = std::move(spelled);
                break;
            }
        }
    }
    if (reject_no_identity) {
        registry.note_refused_no_identity(&template_decl);
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::string key;
            if (!spell_canonical(template_decl, mapping, st, pack_mapping,
                                  key)) {
                key = "<unspellable>";
            }
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject no-identity"
                          " %s\n", key.c_str());
        }
        return nullptr;
    }
    if (!bad_arg.empty()) {
        std::string key;
        if (!spell_canonical(template_decl, mapping, st, pack_mapping, key)) {
            key = "<unspellable>";
        }
        diagnostics.error({std::string(),
                           static_cast<std::uint32_t>(
                               template_decl.start_loc.line),
                           static_cast<std::uint32_t>(
                               template_decl.start_loc.column)},
            "non-type template argument `" + bad_arg + "` for parameter `"
            + bad_param + "` of `" + key
            + "` names a constant object instead of its value: it could not"
              " be folded, so this key would be shared by every instance"
              " ([temp.type]/1)");
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject per-instance-arg"
                          " %s\n", key.c_str());
        }
        return nullptr;
    }
    if (reject_dependent || reject_identity || reject_unresolved
        || reject_primary_member) {
        std::string key;
        if (!spell_canonical(template_decl, mapping, st, pack_mapping, key)) {
            key = "<unspellable>";
        }
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject %s %s\n",
                          reject_unresolved ? "unresolved-name"
                              : (reject_primary_member ? "primary-member-arg"
                              : (reject_identity ? "identity-key"
                                                 : "dependent-key")),
                          key.c_str());
        }
        if (reject_dependent) {
            // ARMED (#1201, C-4 rule (a)). Every raising site asks
            // `request_key_is_dependent` first, so reaching here is a
            // COMPILER invariant violation: some path built a mapping
            // that still binds an unbound template parameter and asked
            // to file it anyway.
            diagnostics.error({},
                "internal: instantiation requested with a still-dependent"
                " key `" + key + "` — the tree is unfinished at this point"
                " and filing it would create an instance no use site can"
                " find (#854 / #1201); this is a compiler defect, not an"
                " error in the input");
        }
        return nullptr;
    }

    // CB-83 (perf): cache hits in the registry are the dominant
    // pattern in heavy-template tests (chrono / ratio — a single
    // `ratio<60, 1>` is requested 60+ times during a single
    // duration_basic.in compile). The full `synth_template_id`
    // builds a fresh Node tree (deep_copy of each mapped arg)
    // before we even consult the registry — wasted on hits. Try
    // the fast path: `spell_canonical` writes the canonical name
    // directly into a string without allocating any Node.
    // Falls back to `synth_template_id` only when the fast path
    // bails (unnamed-defaulted params that need substitution).
    std::string canonical;
    NodePtr synth;
    NoIdentityArg noid;
    // #1228 — C-4 rule (a), the KEY-SPELLING arm. Until now an argument
    // the engine could not spell was filled with the bare string
    // `<expr>` at BOTH the fast and the slow path, so every unspellable
    // argument in the TU produced the SAME key and collided onto one
    // instance. `spell_with_st` now declines instead, and a declined
    // key is a REFUSED request: no body, no `static`, no members
    // shared with an unrelated instantiation — the use site becomes a
    // Placeholder carrying this location. `noid.hit` separates it from
    // `spell_canonical`'s ordinary shape bail, which still falls back
    // to `synth_template_id`.
    auto refuse_no_identity = [&](const NoIdentityArg& n) {
        // `M<I>::type` may be the type of an expression over a class that another
        // request makes: this one waits as long as the others get on.
        if (spec_pick_wait) {
            *spec_pick_wait = true;
            return nullptr;
        }
        registry.note_refused_no_identity(&template_decl);
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject no-identity"
                          " <%s> (template at %u:%u)\n",
                          n.desc.c_str(),
                          static_cast<unsigned>(template_decl.start_loc.line),
                          static_cast<unsigned>(
                              template_decl.start_loc.column));
        }
        return nullptr;
    };
    // Filed now, `tuple<range_difference_t<V>, int&>` would be an instance beside `tuple<long, int&>` that no use
    // of the type finds.
    if (spec_pick_wait || argument_wait) {
        const auto waits = [&](const Node* arg) { return arg && holds_type_not_known_yet(*arg, st); };
        if (std::any_of(mapping.begin(), mapping.end(), [&](const auto& bound) { return waits(bound.second); })
            || std::any_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& bound) {
                   return std::any_of(bound.second.begin(), bound.second.end(), waits);
               })) {
            if (spec_pick_wait) *spec_pick_wait = true;
            else argument_wait->not_known = true;
            if (spec_pick_wait || argument_wait->may_wait) return nullptr;
        }
    }
    // `common_type<long, iterator_traits<It>::difference_type>`, read while the constraint that chooses another type had
    // no answer: there is no such type, and no such class. (Its own `decay_t` of it would ask for the next one, for ever.)
    const auto missing = [&](const Node* arg) {
        if (!arg || (arg->kind != NodeKind::QualifiedName && arg->kind != NodeKind::TemplateId)) return false;
        const NodePtr type = template_id_names_alias_template(*arg) && args_are_concrete(*arg) ? try_reduce_alias_template_id(*arg, st)
                                                                                               : nullptr;
        return semantics::holds_missing_member(type ? *type : *arg, st, &st.root());
    };
    if (std::any_of(mapping.begin(), mapping.end(), [&](const auto& bound) { return missing(bound.second); })
        || std::any_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& bound) {
               return std::any_of(bound.second.begin(), bound.second.end(), missing);
           })) return nullptr;
    // `Kind<conditional_t<(g(1) < 0), int*, A>>` before the call has a value: read on a guess, the key would be that
    // of another class.
    const long read_on_a_guess = undecided_alias_pick_count();
    const auto rests_on_a_call = [&] {
        if (undecided_alias_pick_count() == read_on_a_guess) return false;
        const auto hangs = [&](const Node* arg) { return arg && semantics::type_hangs_on_a_call(*arg, st); };
        if (std::none_of(mapping.begin(), mapping.end(), [&](const auto& bound) { return hangs(bound.second); })
            && std::none_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& bound) {
                   return std::any_of(bound.second.begin(), bound.second.end(), hangs);
               })) return false;
        // The body of an instance is scanned once: its request is kept until the call has the value.
        if (spec_pick_wait) *spec_pick_wait = true;
        else if (argument_wait) argument_wait->not_known = true;
        return true;
    };
    if (!spell_canonical(template_decl, mapping, st, pack_mapping, canonical,
                          &noid)) {
        if (rests_on_a_call()) return nullptr;
        if (noid.hit) return refuse_no_identity(noid);
        synth = synth_template_id(template_decl, mapping, st, pack_mapping,
                                   registry.root_ast());
        if (!synth) return nullptr;
        canonical.clear();
        // #359: spell through the alias-reduce hook, exactly like
        // the fast path above. A hookless spelling here keys the
        // registry under an alias-bearing name (`Box<int, Id<int>>`
        // when an unnamed defaulted param's default is an alias-TID
        // that `build_mapping` substitutes verbatim) — a spelling no
        // hooked consumer (lookup.cpp / lower_type.cpp) ever
        // produces, so every use-site lookup misses and lowers as a
        // Placeholder.
        //
        // #1228, THE LAST HOLE, now CLOSED. The slow path is reached
        // only for an UNNAMED defaulted parameter (`template <class T,
        // class = enable_if_t<P<T>>>`), whose default is substituted
        // DURING `instantiate_all` and therefore never seen by the
        // `fold_variable_templates` / `fold_template_arg_constants`
        // STEPs that run before it (compiler.cpp run_pipeline):
        // `!std::is_integral_v<float>` used to reach the speller as a
        // live UnaryOp over a variable template, decline, and get
        // filled with the bare `<expr>` — ONE key for every slow-path
        // failure in the TU, so `A<void, decltype(f())>` and `B<void,
        // decltype(f())>` collapsed onto one instance, one body, one
        // `static`. `synth_template_id` now runs those same two folds
        // over that one argument (`fold_substituted_default`), so the
        // engine spells `g<float, std::enable_if_t<true>>` and the
        // fallback is unreachable rather than guarded — it is gone.
        //
        // What is left is a genuine no-identity key, and it is refused
        // exactly like the fast path's. The refusal is ATTRIBUTED
        // first: `spell_with_st` on the whole TemplateId can only name
        // the TemplateId, which says nothing in the Placeholder that
        // follows, so each ARGUMENT is re-asked through the SAME engine
        // (the fast path asks argument by argument for this very
        // reason) and the first one that declines names the refusal.
        if (!spell_with_st(*synth, canonical, st, &noid)) {
            if (synth->children.size() >= 2 && synth->children[1]) {
                for (const auto& a : synth->children[1]->children) {
                    if (!a) continue;
                    std::string probe;
                    NoIdentityArg arg_noid;
                    if (!spell_with_st(*a, probe, st, &arg_noid)
                        && arg_noid.hit) {
                        noid = std::move(arg_noid);
                        break;
                    }
                }
            }
            return refuse_no_identity(noid);
        }
    }
    if (rests_on_a_call()) return nullptr;
    // Save the unprefixed (bare) function-template name so the new
    // method instance's IR Function gets `fn->name = "eb<int, int>"`
    // when the outer class instance owns it — the IR dump prepends
    // `owning_class.name::` automatically, so a prefixed canonical
    // here would print as `V<int>::V<int>::eb<int, int>`.
    const std::string bare_canonical = canonical;
    // The same registry owner prefix is used when lookup reads a filed
    // member-template instance (#2261); type-argument qualification
    // deliberately has a different rule for dependent owner chains.
    std::string owner_prefix;
    canonical::spell_member_template_owner_prefix(
        st.primary_for_template_decl(&template_decl), outer_class_inst,
        owner_prefix);
    canonical.insert(0, owner_prefix);
    // #357 — namespace disambiguation. `spell_canonical` names the
    // instance after the template's own leaf name, so `A::X<int>` and
    // `B::X<int>` both key as `X<int>`: the second `add` overwrites the
    // by-name view and every later name-only consumer (member-call
    // resolution, IR class lookup) reuses the wrong body. When the bare
    // key is already held by an instance of a DIFFERENT template_decl,
    // qualify this one with its enclosing namespace — that is exactly
    // the spelling `canonical::spell` produces for a qualified use site
    // (`B::X<int>`), which consumers try before falling back to the
    // bare name. Gated on a real cross-namespace clash so an
    // unambiguous TU keys (and dumps) byte-identically to before, and
    // so the function-template overloads that intentionally share a
    // canonical name (see the dedup note below) keep sharing it.
    if (const Node* ns_wrapped = template_wrapped_decl(template_decl)) {
        if (template_name_is_ambiguous(template_decl_name(*ns_wrapped))
            && registry.find(canonical)
            && !registry.find_for_template(&template_decl, canonical)) {
            const std::string ns = namespace_prefix_of(&template_decl);
            if (!ns.empty()) canonical = ns + "::" + canonical;
        }
    }
    // Function-template overload-aware dedup. Two function-template
    // primaries can share a name AND produce the same canonical
    // for the same args: `mismatch(I1,I1,I2)` and
    // `mismatch(I1,I1,I2,I2)` both yield `mismatch<int*, int*>`.
    // The plain by-name lookup would alias the second onto the
    // first instance, dropping its body (4-arg calls would route
    // into the 3-arg body — a use-after-free on the dropped 4th
    // arg's storage at runtime). `find_for_template` keys on
    // (template_decl, canonical) so each overload gets its own
    // cache slot while the canonical name (used by the
    // `--dump-instantiations` golden output and downstream name-
    // only consumers like `resolve_member_call`) stays unchanged.
    // SIGSEGV repro: tests/std/algorithm/mismatch.in.
    if (Instance* existing = const_cast<Instance*>(
            registry.find_for_template(&template_decl, canonical))) {
        return existing;
    }
    // c6f4b — `find_existing_instance`: the key above is the ONE
    // spelling a request files under; a lookup-only caller stops here
    // rather than filing (the #854 rule: an inference never raises a
    // request).
    if (find_only) return nullptr;
    // `U<int>` asked for by a constant in the body of `U<int>`: it is made already.
    if (g_layout_instances_deep && InstanceBeingMade::has(template_decl, canonical)) {
        note_class_request_waited_for();
        return nullptr;
    }
    const InstanceBeingMade being_made(template_decl, canonical);

    // Cache miss — now we genuinely need the `synth` TemplateId
    // tree (used by `substitute` as the self-reference for
    // injected-class-name substitution, plus stashed on the new
    // Instance as `synth_args_tree`). Build it now if the
    // fast-path `spell_canonical` skipped it.
    if (!synth) {
        synth = synth_template_id(template_decl, mapping, st, pack_mapping,
                                   registry.root_ast());
        if (!synth) return nullptr;
    }
    if (synth->children.size() >= 2 && synth->children[1]) write_block_aliases_out(synth->children[1]);

    // Specialisation lookup: if the primary template has an explicit
    // or partial specialisation matching this mapping, materialise
    // from the spec's body instead of the primary's. The canonical
    // name (`f<int>`, `Box<int*>`) stays the same — only the body
    // (and the substitution map applied to it) changes.
    //
    // For an explicit spec, the returned spec_mapping is empty —
    // substitute deep-copies the spec body verbatim.
    // For a partial spec, the returned spec_mapping holds bindings
    // for the spec's own template parameters (e.g. `T → int` when
    // a `template<T> struct Box<T*>` matched `Box<int*>`).
    const Node* body_source = template_wrapped_decl(template_decl);
    if (!body_source) return nullptr;
    // Forward-decl-as-primary recovery: a class template can be split
    // across a forward declaration and the body-bearing redeclaration
    // (e.g. `<chrono>`'s `template<class Rep, class Period = ratio<1>>
    // class duration;` ahead of `template<class Rep, class Period>
    // class duration { … };` to break the time_point<duration<…>>
    // cycle). `collect_templates` keys by template name and keeps
    // first-seen, so the request here may point at the body-less
    // forward; substituting that yields a method-less ClassDecl and
    // breaks member lookup (CB-48). Swap in the body-bearing sibling
    // for the substitute step while leaving the primary's identity
    // intact — `mapping` is keyed by template-param NAME, which
    // matches across redeclarations of the same template, and specs
    // stay attached to whichever primary `scope_builder` linked them
    // to (typically the forward, since it appears first).
    if (body_source->kind == NodeKind::ClassDecl
        && !class_template_has_body(*body_source)) {
        if (Declaration* prim =
                st.primary_for_template_decl(&template_decl)) {
            if (prim->owning_scope) {
                if (const auto* siblings =
                        prim->owning_scope->find_direct(prim->name)) {
                    for (Declaration* sib : *siblings) {
                        if (!sib || sib == prim) continue;
                        if (!sib->is_template
                            || !sib->template_decl_node) continue;
                        const Node* sw =
                            template_wrapped_decl(*sib->template_decl_node);
                        if (sw && sw->kind == NodeKind::ClassDecl
                            && class_template_has_body(*sw)) {
                            body_source = sw;
                            break;
                        }
                    }
                }
            }
        }
    }
    SubstitutionMap effective_mapping = mapping;
    SubstitutionPackMap effective_pack_mapping = pack_mapping;
    SpecMatch spec_match;
    if (Declaration* primary =
            st.primary_for_template_decl(&template_decl)) {
        // Spec matching runs against the user's actual arg list (the
        // synthesised TemplateArgList we just built for canonical
        // naming carries that information). For variadic primaries
        // this list has pack elements already inlined.
        std::vector<const Node*> requested_args;
        if (synth && synth->children.size() >= 2
            && synth->children[1]->kind == NodeKind::TemplateArgList) {
            for (const auto& c : synth->children[1]->children) {
                requested_args.push_back(c.get());
            }
        }
        EnclosingInstance enclosing;
        enclosing.instance = outer_class_inst;
        const long asked = class_requests_waited_for(), guesses = undecided_alias_pick_count();
        spec_match = select_specialization(st, *primary, requested_args,
                                           enclosing);
        // `pair<D, U, decay_t<D>, U>` with a member `D` of a class that is just being made: the key has read
        // both as `long long`, so the pick compares what the key says.
        if (!spec_match.spec && undecided_alias_pick_count() != guesses && class_requests_waited_for() != asked) {
            std::vector<const Node*> read = requested_args;
            std::vector<NodePtr> types;
            for (const Node*& a : read) {
                NodePtr type = a ? alias_reduce_hook(st)(*a) : nullptr;
                if (!type && a && a->kind == NodeKind::QualifiedName) type = reduce_member_alias_for_key(*a, st);
                if (!type) continue;
                a = type.get();
                types.push_back(std::move(type));
            }
            SpecMatch again = types.empty() ? SpecMatch{} : select_specialization(st, *primary, read, enclosing);
            if (again.spec) {
                spec_match = std::move(again);
                for (NodePtr& t : types) spec_match.mapping_storage.push_back(std::move(t));
            }
        }
        if (!spec_match.spec && primary->kind == DeclKind::Function) {
            if (const Declaration* declared =
                    specialized_declaration_of(st, *primary)) {
                spec_match =
                    select_specialization(st, *declared, requested_args,
                                          enclosing);
            }
        }
        if (spec_match.constraint_undecided && spec_pick_wait) {
            *spec_pick_wait = true;   // #3002 — see g_spec_pick_wait_out
            return nullptr;
        }
        if (spec_match.constraint_undecided && spec_pick_asks
            && (class_requests_waited_for() != asked || (spec_match.ambiguous && pass_follows))) {
            *spec_pick_asks = true;
            return nullptr;
        }
        if (spec_match.ambiguous && std::getenv("CPPLET_DBG_CHAIN")) {
            // [temp.spec.partial.match]/1.3 makes this use ill-formed
            // when the class is implicitly instantiated; cpplet still
            // uses the PRIMARY, silently, as before — arming the
            // diagnostic needs the [temp.inst] consumer points and the
            // alias-spelled ordering misses first (#1598).
            std::string key;
            if (!spell_canonical(template_decl, mapping, st, pack_mapping,
                                 key)) {
                key = "<unspellable>";
            }
            std::fprintf(stderr,
                         "[DBG-CHAIN] ambiguous partial specializations of"
                         " %s (primary used, #1598)\n",
                         key.c_str());
        }
        if (spec_match.spec) {
            body_source = spec_match.spec->ast_node;
            effective_mapping = std::move(spec_match.spec_mapping);
            effective_pack_mapping = std::move(spec_match.spec_pack_mapping);
        }
    }

    // From here on, instead of `pack_mapping` use
    // `effective_pack_mapping` (might have been replaced with the
    // matched spec's pack bindings).
    (void)pack_mapping;

    // Outer-class-template binding (member-template-of-class-template
    // path). When `outer_class_inst` is supplied, augment the
    // effective mapping with the outer template's params bound to
    // the outer instance's specialisation args — so the substituted
    // body sees `T → P` alongside the inner `Args → int, int`.
    // Without this, field references in the body (`_size`, `_cap`)
    // would stay pinned to the primary's slots and lower as
    // "ambiguous or unresolved name" at the IR phase.
    // Owns the outer arguments the bindings below point into (#2127).
    std::vector<NodePtr> outer_binding_storage;
    augment_class_template_bindings(outer_class_inst, effective_mapping,
        effective_pack_mapping, outer_binding_storage, st, &registry);
    // Function parameter pack expansion: when the wrapped decl is a
    // FuncDef / FuncDecl (or a member ctor/dtor of a class instance)
    // whose ParamList contains a pack ParamDecl, expand that
    // ParamDecl into N concrete ParamDecls with fresh identifier
    // names (`<orig>_0`, `<orig>_1`, …), and add a function-pack
    // binding (`<orig>` → list of fresh-name NameRefs). Subsequent
    // substitute() then expands any `args...` body references via
    // the combined map.
    //
    // The expansion mutates a deep-copy of the body — we never touch
    // the source template tree.
    NodePtr local_body = deep_copy(*body_source);
    if (spec_match.spec)
        take_default_arguments(*local_body, *template_wrapped_decl(template_decl), mapping, pack_mapping,
                               st.target_info());
    SubstitutionPackMap combined_pack = effective_pack_mapping;
    // Helper: expand pack ParamDecl(s) inside a ParamList at
    // `params_idx` of `fn_node` (a FuncDef/FuncDecl/CtorDef/CtorDecl).
    // Bindings are accumulated into `out_pack` so the caller's
    // subsequent substitute() can rewrite `args...` references in
    // the body.
    auto expand_fn_pack_params = [&](Node& fn_node,
                                      std::size_t params_idx,
                                      SubstitutionPackMap& out_pack) {
        if (fn_node.children.size() <= params_idx) return;
        if (!fn_node.children[params_idx]
            || fn_node.children[params_idx]->kind != NodeKind::ParamList) {
            return;
        }
        Node& pl = *fn_node.children[params_idx];
        std::vector<NodePtr> new_children;
        new_children.reserve(pl.children.size());
        for (auto& pd_ptr : pl.children) {
            if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl
                || !pd_ptr->is_pack) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            Node& pd = *pd_ptr;
            if (pd.children.size() < 1) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            const Node& pack_type_raw = *pd.children[0];
            const Node* pack_type_ptr = &pack_type_raw;
            std::vector<const Node*> pack_wrappers;
            while (pack_type_ptr
                   && (pack_type_ptr->kind == NodeKind::ReferenceType
                       || pack_type_ptr->kind == NodeKind::QualifiedType
                       || pack_type_ptr->kind == NodeKind::PointerType)
                   && !pack_type_ptr->children.empty()) {
                pack_wrappers.push_back(pack_type_ptr);
                pack_type_ptr = pack_type_ptr->children[0].get();
            }
            // #2813 — a COMPOUND pattern (`const S<T>&...`, `P<T, U>&...`)
            // expands per element through the shared function-type arm
            // of substitute ([temp.variadic]/5), which binds every pack
            // the pattern names to its i-th element; the NameRef-core
            // path below replays only wrappers around a bare pack name.
            std::vector<NodePtr> compound_types;
            if (pack_type_ptr && pack_type_ptr->kind != NodeKind::NameRef) {
                Node signature;
                signature.kind = NodeKind::FunctionType;
                auto spl = std::make_unique<Node>();
                spl->kind = NodeKind::ParamList;
                auto spd = std::make_unique<Node>();
                spd->kind = NodeKind::ParamDecl;
                spd->is_pack = true;
                spd->children.push_back(deep_copy(pack_type_raw));
                spl->children.push_back(std::move(spd));
                signature.children.push_back(std::move(spl));
                SubstitutionResult expanded = substitute(
                    signature, effective_mapping, effective_pack_mapping, st.target_info());
                bool usable = expanded.ok && expanded.tree
                    && !expanded.tree->children.empty() && expanded.tree->children[0];
                if (usable) {
                    for (auto& epd : expanded.tree->children[0]->children) {
                        if (!epd || epd->kind != NodeKind::ParamDecl || epd->is_pack
                            || epd->children.empty() || !epd->children[0]
                            || epd->children[0]->kind == NodeKind::PackExpansion) {
                            usable = false;
                            break;
                        }
                        compound_types.push_back(std::move(epd->children[0]));
                    }
                }
                if (!usable) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
            } else if (!pack_type_ptr) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            const std::vector<const Node*>* elements = nullptr;
            if (compound_types.empty() && pack_type_ptr->kind == NodeKind::NameRef) {
                auto pit = effective_pack_mapping.find(pack_type_ptr->text);
                if (pit == effective_pack_mapping.end()) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                elements = &pit->second;
            }
            const std::size_t element_count =
                elements ? elements->size() : compound_types.size();
            std::string_view func_pack_name;
            if (pd.children.size() >= 2
                && pd.children[1]->kind == NodeKind::NameRef) {
                func_pack_name = pd.children[1]->text;
            }
            std::vector<const Node*> fresh_refs;
            for (std::size_t e = 0; e < element_count; ++e) {
                auto npd = std::make_unique<Node>();
                npd->kind = NodeKind::ParamDecl;
                npd->start_loc = pd.start_loc;
                npd->end_loc = pd.end_loc;
                NodePtr elem_type = elements ? deep_copy(*(*elements)[e])
                                             : std::move(compound_types[e]);
                // Replay the complete declarator, including Ts*&...
                // and deeper pointer/cv layers, with the shared payload
                // copy contract (in particular the & versus && stamp).
                // A compound element is already the whole substituted
                // pattern.
                for (auto it = pack_wrappers.rbegin();
                     elements && it != pack_wrappers.rend(); ++it) {
                    auto wrap = std::make_unique<Node>();
                    copy_node_payload(*wrap, **it, CopyResolvedDecl::No);
                    wrap->children.push_back(std::move(elem_type));
                    elem_type = std::move(wrap);
                }
                npd->children.push_back(std::move(elem_type));
                if (!func_pack_name.empty()) {
                    std::string fresh_str;
                    fresh_str.reserve(func_pack_name.size() + 4);
                    fresh_str.append(func_pack_name.data(),
                                      func_pack_name.size());
                    fresh_str.push_back('_');
                    fresh_str += std::to_string(e);
                    auto fresh_name = std::make_unique<Node>();
                    fresh_name->kind = NodeKind::NameRef;
                    fresh_name->text = st.intern(fresh_str);
                    fresh_name->start_loc = pd.start_loc;
                    fresh_name->end_loc = pd.end_loc;
                    fresh_refs.push_back(fresh_name.get());
                    npd->children.push_back(std::move(fresh_name));
                }
                new_children.push_back(std::move(npd));
            }
            if (!func_pack_name.empty()) {
                auto& list = out_pack[func_pack_name];
                for (const Node* n : fresh_refs) list.push_back(n);
            }
        }
        pl.children = std::move(new_children);
    };
    // Top-level FuncDef/FuncDecl: params at children[2].
    if (local_body->kind == NodeKind::FuncDef
        || local_body->kind == NodeKind::FuncDecl) {
        expand_fn_pack_params(*local_body, 2, combined_pack);
    }
    // CB-189(c) — Top-level CtorDef/CtorDecl: params at children[1].
    // Pack expansion previously only fired for FuncDef/FuncDecl, so a
    // canonical `template<class F, class... Args> thread(F, Args...)`
    // ctor kept `args` as a single unexpanded `(ParamDecl pack)` and
    // the closure inside its body had only `f` as a captured field —
    // missing `args_0, args_1, …`. Routing CtorDef through the same
    // helper expands the pack params and seeds `combined_pack` so
    // `args...` references in the ctor body / closure body substitute
    // properly. Same params index (children[1]) as in
    // `find_param_in_root` above.
    if (local_body->kind == NodeKind::CtorDef
        || local_body->kind == NodeKind::CtorDecl) {
        expand_fn_pack_params(*local_body, 1, combined_pack);
    }
    // CB-183.d — Class instance: walk ClassBody methods and expand
    // each method's pack ParamDecls SEPARATELY (each method gets its
    // own per-method pack_mapping so different methods' `args` packs
    // don't collide). Substitute then runs once over the whole class
    // body using effective_pack_mapping; the per-method PackExpansion
    // references in bodies have been pre-substituted inline by
    // walking each method with its own combined map.
    // The members of a nested class (`struct N { void f(A... a); };`) and of a class within a function the same.
    // `heading_of_class`: the template parameters of the class, where it is a member template.
    std::function<void(Node&, const Node*)> expand_members;
    const std::function<void(Node&)> expand_local_classes = [&](Node& n) {
        for (auto& c : n.children) {
            if (c && c->kind == NodeKind::ClassDecl) expand_members(*c, nullptr);
            else if (c) expand_local_classes(*c);
        }
    };
    expand_members = [&](Node& cls, const Node* heading_of_class) {
        Node* class_body = nullptr;
        for (auto& c : cls.children) {
            if (c && c->kind == NodeKind::ClassBody) {
                class_body = c.get();
                break;
            }
        }
        if (class_body) {
            for (auto& member : class_body->children) {
                if (!member) continue;
                if (member->kind == NodeKind::ClassDecl) {
                    expand_members(*member, heading_of_class);
                    continue;
                }
                // Find the inner fn-like node (peeling
                // DeclModifierList without losing the wrapper).
                Node* fn_node = member.get();
                if (fn_node->kind == NodeKind::DeclModifierList) {
                    for (auto& mc : fn_node->children) {
                        if (!mc) continue;
                        NodeKind kk = mc->kind;
                        if (kk == NodeKind::FuncDef
                            || kk == NodeKind::FuncDecl
                            || kk == NodeKind::CtorDef
                            || kk == NodeKind::CtorDecl) {
                            fn_node = mc.get();
                            break;
                        }
                    }
                }
                // Of a member template too: `template <class X> int call(X, A... a)`
                // of `S<int, char>` has a parameter for each argument of its class.
                NodePtr member_template;
                if (fn_node->kind == NodeKind::TemplateDecl) {
                    const Node& heading = *fn_node;
                    fn_node = const_cast<Node*>(template_wrapped_decl(heading));
                    if (!fn_node) continue;
                    // The functions of a member class template: `call(A... a)` of
                    // `template <class F> struct Impl` in `S<int, char>`.
                    if (fn_node->kind == NodeKind::ClassDecl) {
                        expand_members(*fn_node, heading.children[0].get());
                        continue;
                    }
                    member_template = deep_copy(*member);
                } else if (heading_of_class) {
                    member_template = deep_copy(*member);
                }
                const NodeKind k = fn_node->kind;
                std::size_t params_idx = SIZE_MAX;
                if (k == NodeKind::FuncDef
                    || k == NodeKind::FuncDecl) {
                    params_idx = 2;
                } else if (k == NodeKind::CtorDef
                           || k == NodeKind::CtorDecl) {
                    params_idx = 1;
                }
                if (params_idx == SIZE_MAX) continue;
                expand_local_classes(*fn_node);
                // Per-method local pack mapping starts from the
                // outer class's mapping. Mutates `fn_node` in place
                // (expanding its pack ParamDecls) and records the
                // function-pack binding so the body's `args...`
                // expansions can find their fresh names.
                SubstitutionPackMap per_method = effective_pack_mapping;
                expand_fn_pack_params(*fn_node, params_idx, per_method);
                // If per-method gained a new function-pack binding
                // (vs the outer pack mapping), pre-substitute the
                // OUTER member node (DeclModifierList if any) with
                // the per-method mapping so `args...` body refs
                // rewrite to the fresh per-method names AND the
                // wrapping modifiers (`virtual`, `constexpr`) stay
                // attached.
                if (member_template
                    && expands_with_own_pack(*member, heading_of_class, per_method, effective_pack_mapping)) {
                    member = std::move(member_template);   // it waits for that pack
                    continue;
                }
                if (per_method.size() > effective_pack_mapping.size()) {
                    SubstitutionResult pre =
                        substitute(*member, effective_mapping,
                                    per_method, st.target_info());
                    if (pre.ok && pre.tree) {
                        member = std::move(pre.tree);
                    }
                }
            }
        }
    };
    if (local_body->kind == NodeKind::ClassDecl) expand_members(*local_body, nullptr);
    else if (!effective_pack_mapping.empty()) expand_local_classes(*local_body);

    // Injected-class-name expansion: when materialising a class
    // template, bare NameRef references to the class itself inside
    // the body (`Box`, with no `<…>`) refer to the current
    // specialisation per [class.pre]/2. Substitute rewrites those
    // into the synth TemplateId so the post-substitution AST
    // carries `Box<P>` everywhere the source spelled bare `Box`.
    // Without this, the IR lowerer hits the primary class
    // template's Declaration (kind=Type but no concrete IR Class)
    // and lowers reference / value types of the bare name as
    // null-pointee.
    InjectedClassNameMap injected;
    // A requires-clause may stand between the parameters and the class.
    if (template_decl.children.size() >= 2
        && template_decl.children.back()
        && template_decl.children.back()->kind == NodeKind::ClassDecl) {
        if (Declaration* primary =
                st.primary_for_template_decl(&template_decl)) {
            if (primary->kind == DeclKind::Type && synth) {
                injected.synth_template_id = synth.get();
                injected.name = primary->name;
                injected.decls[primary] = synth.get();
                // CB-75's `injected.primary_class_scope` used to be
                // computed here — `scope_for(primary->ast_node)` drilled
                // through the interposed TemplateParams wrapper so
                // substitute could compare an inner Decl's owning scope
                // against the primary's class BODY. C-2 replaced that
                // one-scope comparison with `scope_inside_template`
                // (scope.h), which needs no anchor: the TemplateParams
                // wrapper this code drilled PAST is exactly what the
                // predicate looks for.
                // The class scope also holds Function-kind Declarations
                // for the ctors, all registered under the class's bare
                // name. Inside the body, lookup of `Box` from a method
                // / param type walks class scope first and binds the
                // NameRef's `resolved_decl` to a ctor Decl rather than
                // the class type one (the latter lives in the outer
                // scope). Map those Function entries to the same synth
                // TemplateId so the type-context use sites get the
                // same rewrite. Ctor name slots in CtorDef / CtorDecl
                // never carry `resolved_decl` (the resolver leaves
                // them unbound), so this map can't accidentally
                // rewrite the ctor's own name.
                // `primary->introduced_scope` is the TemplateParams
                // scope (interposed between the outer scope and the
                // class body); the ctor Decls live in the class scope
                // nested under it. Look the class scope up directly
                // by its AST node — `register_struct_decl` binds it
                // via `bind_node_scope(&sd, class_scope)`.
                //
                // w19 — a PARTIAL specialisation's body (`body_source`
                // = `spec_match.spec->ast_node`) has its OWN class
                // scope, not the primary's: its injected-class-name is that scope's
                // `owning_decl` (the lookup's `inject_candidate` puts
                // exactly that Declaration into the set, and since
                // #1727 strips the own ctors it is the ONLY candidate,
                // so the NameRef pins to it), and its ctors are filed
                // there. Map both, exactly as the primary's — else a
                // member's `expected` return type stays the
                // specialisation's template Declaration and the call's
                // result is untyped.
                auto map_class_scope = [&](const Scope* class_scope) {
                    if (!class_scope) return;
                    if (const Declaration* own = class_scope->owning_decl;
                        own && own->kind == DeclKind::Type
                        && own->name == primary->name) {
                        injected.decls[own] = synth.get();
                    }
                    if (const auto* hit =
                            class_scope->find_direct(primary->name)) {
                        for (Declaration* d : *hit) {
                            if (d && d->kind == DeclKind::Function) {
                                injected.decls[d] = synth.get();
                            }
                        }
                    }
                };
                const Scope* primary_scope = st.scope_for(primary->ast_node);
                map_class_scope(primary_scope);
                if (spec_match.spec && spec_match.spec->ast_node) {
                    const Scope* spec_scope =
                        st.scope_for(spec_match.spec->ast_node);
                    if (spec_scope && spec_scope != primary_scope) {
                        map_class_scope(spec_scope);
                    }
                }
            }
        }
    }
    // CB-212 Phase 4: alias-template-reduce the mapping VALUES
    // before substituting the body. Without this, when the
    // call chain reaches this materialiser via a substituted
    // outer body (`operator|<vector<int>&>(...)` whose body
    // calls `ref_view<remove_cvref_t<R>>(...)` with
    // R = vector<int>&), the input mapping carries
    // `[R → remove_cvref_t<vector<int>&>]` — an alias-TID.
    // Substituting the ref_view body with that mapping types
    // `r_` as `remove_cvref_t<vector<int>&>&`, the body's
    // `ranges::size(*r_)` then fails to instantiate
    // `__size_fn::operator()<vector<int>&>` (the picker can't
    // match a templated operator() against an alias-TID arg),
    // and the runtime falls into the CPO primary's recursive
    // stub. Phase 3's hook only canonicalised the registry KEY;
    // body substitution needs the reduced VALUES too. Storage
    // for the reduced trees lives in `mapping_reduced_storage`
    // for the rest of this scope.
    SubstitutionMap reduced_mapping;
    std::vector<NodePtr> mapping_reduced_storage;
    // `Block<decltype(p), D>`: `p` is a local of whoever wrote the argument.
    const auto with_named_decltypes = [&](const Node* v) -> const Node* {
        if (v && has_block_alias_of_template(*v)) {
            NodePtr written = deep_copy(*v);
            write_block_aliases_out(written);
            mapping_reduced_storage.push_back(std::move(written));
            v = mapping_reduced_storage.back().get();
        }
        if (!v || v->kind == NodeKind::DecltypeExpr || !subtree_has_decltype(*v)) return v;
        NodePtr named = deep_copy(*v);
        if (!name_nested_decltypes(*named, st)) return v;
        mapping_reduced_storage.push_back(std::move(named));
        return mapping_reduced_storage.back().get();
    };
    for (const auto& kv : effective_mapping) {
        const Node* v = with_named_decltypes(kv.second);
        if (NodePtr collapsed = v ? collapsed_reference_argument(*v, st) : nullptr) {
            mapping_reduced_storage.push_back(std::move(collapsed));
            reduced_mapping[kv.first] = mapping_reduced_storage.back().get();
            continue;
        }
        if (v && v->kind == NodeKind::TemplateId) {
            if (NodePtr reduced = try_reduce_alias_template_id(*v, st)) {
                // aliasdecl — an alias template whose type-id IS a
                // `decltype` (`it_t<V> = decltype(beg(dv<V&>()))`)
                // reduces to that DecltypeExpr. The KEY does not stop
                // there (`spell_arg_via_hook` re-runs the hook, whose
                // `try_reduce_decltype_arg` leg infers the type), so
                // neither may the body: the #1481 arm below, for the
                // same node reached one hop later. Unanswered, the
                // DecltypeExpr is kept as before.
                if (reduced->kind == NodeKind::DecltypeExpr) {
                    if (NodePtr denoted = try_reduce_decltype_arg(*reduced, st)) {
                        reduced = std::move(denoted);
                    }
                }
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
        }
        // Same treatment for a class-scope alias NameRef whose chain
        // ends in `Cls<args>::member` (`map<int,int>::iterator`).
        // C-5a: the registry KEY no longer needs this — the ONE engine
        // peels it — but the BODY does. Retiring this site alone left
        // `reverse_iterator`'s `(Field current ?)` untyped and minted
        // `allocation_result<char*, size_type>`: the instance's fields
        // stay typed through the alias NameRef and member access
        // through them has no class to look the member up in. A
        // speller cannot type a field.
        if (v && v->kind == NodeKind::NameRef) {
            if (NodePtr reduced = try_reduce_alias_nameref(*v, st)) {
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
            if (NodePtr path = path_of_hidden_class(*v, template_decl, st)) {
                mapping_reduced_storage.push_back(std::move(path));
                reduced_mapping[kv.first] = mapping_reduced_storage.back().get();
                continue;
            }
        }
        // #1861 — a QUALIFIED alias-member argument
        // (`Val<O::al::value_type>`) reaches the body as the type the
        // KEY already spelled it as (`Val<int>`), reduced ONCE here by
        // the same reducer the key path uses (`try_reduce_qname_member`,
        // whose #1496 r2 walk starts at the FIRST component's pin — the
        // name as the resolver bound it where it was WRITTEN, for every
        // owner kind: namespace, class, local class, member class).
        // Without this the body kept the written spelling and the
        // lowerer's alias chase re-looked `O` up BY NAME from the
        // instance's scope chain (the template's), where a global
        // twin `::O` shadows a local / member / nested-namespace `O`,
        // and typed `Val<int>`'s field through the twin. A dependent
        // spelling is left alone (the primary's own body), and a
        // partial reduction is not taken.
        if (v && v->kind == NodeKind::QualifiedName && args_are_concrete(*v)) {
            if (NodePtr reduced = try_reduce_qname_member(*v, st)) {
                if (tree_is_fully_reduced(*reduced)) {
                    mapping_reduced_storage.push_back(std::move(reduced));
                    reduced_mapping[kv.first] =
                        mapping_reduced_storage.back().get();
                    continue;
                }
            }
        }
        // `n::p`, a name of `swap<char>`, is the type that the alias template stands for.
        const Node* named = v;
        for (int hop = 0; named && hop < 16; ++hop) {
            const Node* const next = value_category::alias_hop_through_pin(named);
            if (!next) break;
            named = next;
        }
        if (named != v && named && template_id_names_alias_template(*named) && args_are_concrete(*named)) {
            NodePtr reduced = try_reduce_alias_template_id(*named, st);
            if (reduced && tree_is_fully_reduced(*reduced)) {
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] = mapping_reduced_storage.back().get();
                continue;
            }
        }
        // #1481 - a `decltype(expr)` argument must reach the BODY as
        // the type it DENOTES, not as the DecltypeExpr node. The
        // registry KEY already reduces it (`alias_reduce_hook` ->
        // `try_reduce_decltype_arg`), so without this the two
        // disagree: `forward<decltype(x)>(x)` inside a generic
        // lambda's instance was filed as `forward<int&>` while its
        // body substituted `T&&` to `ReferenceType(DecltypeExpr)` -
        // a shape [dcl.ref]/6's collapser (substitute.cpp) cannot see
        // through, because the collapse test asks whether the
        // SUBSTITUTED child is a `ReferenceType`. The uncollapsed
        // `decltype(x) &&` then read as an RVALUE reference and an
        // LVALUE argument picked `f(int&&)` - a silent wrong value.
        // Same authority as the key (#1203 `infer_decltype_type`), so
        // key and body agree by construction.
        if (v && v->kind == NodeKind::DecltypeExpr) {
            if (NodePtr reduced = try_reduce_decltype_arg(*v, st)) {
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
        }
        reduced_mapping[kv.first] = v;
    }
    effective_mapping = std::move(reduced_mapping);
    for (auto& pack : combined_pack) {
        for (const Node*& v : pack.second) {
            v = with_named_decltypes(v);
            NodePtr collapsed = v ? collapsed_reference_argument(*v, st) : nullptr;
            if (!collapsed) continue;
            mapping_reduced_storage.push_back(std::move(collapsed));
            v = mapping_reduced_storage.back().get();
        }
    }
    // w11-r2 — [temp.arg.nontype]/2: the value a non-type parameter
    // stands for in the BODY is a converted constant expression of the
    // PARAMETER's type. An integer-literal argument is filed as written
    // (`S<2147483647>` for `template<long N>`) and a literal is typed
    // by its suffix and value, so the body's `N + 1` read an `int` and
    // wrapped — in the folder and in the IR alike. The body gets a copy
    // stamped with the parameter's type; the KEY is untouched (the
    // speller reads a literal's value only, and the key was spelled
    // above). Parameter lists: the matched partial specialisation's (or
    // the primary's) and, for a member template, the enclosing class
    // template's; a parameter typed by an earlier type parameter
    // (`template<class T, T v>`) reads that parameter's argument.
    {
        std::vector<const Node*> param_lists;
        auto add_list = [&](const Node* td) {
            if (td && td->kind == NodeKind::TemplateDecl
                && !td->children.empty() && td->children[0]
                && td->children[0]->kind == NodeKind::TemplateParamList) {
                param_lists.push_back(td->children[0].get());
            }
        };
        if (spec_match.spec) add_list(spec_match.spec->template_decl_node);
        else add_list(&template_decl);
        if (outer_class_inst && outer_class_inst->specialization_of) {
            add_list(outer_class_inst->specialization_of->template_decl_node);
        }
        stamp_nttp_arguments(param_lists, effective_mapping,
                             mapping_reduced_storage, st.target_info(), &combined_pack);
    }

    SubstitutionResult sub_result =
        substitute(*local_body, effective_mapping, combined_pack,
                    injected, st.target_info());
    // Canonicalise the substituted body's template arguments: a
    // `typename Trait<A>::type` argument is now
    // `typename Trait<int>::type`, which must reduce to `int` before
    // the next `instantiate_all` round keys a nested instance off it.
    const long no_verdict = semantics::variable_picks_without_a_verdict();
    const long no_type = semantics::arguments_without_a_type();
    if (sub_result.tree) {
        reduce_typename_member_aliases_in_template_args(*sub_result.tree, st);
        // …and the sibling-alias arguments this body still spells in
        // the primary's own vocabulary (`Rev<iterator>`), which would
        // otherwise be filed as a decoy instance. #517 item 3.
        reduce_sibling_alias_template_args(*sub_result.tree, *local_body, st);
        // …and its non-type arguments folded to their values, #2033.
        const ClassInstancesForLayout sizes(registry, diagnostics);
        semantics::convert_objects_to_constants(*sub_result.tree, st);
        if (registry.root_ast()) {
            fold_nttp_args_in_instance_body(*sub_result.tree, st,
                                            registry.root_ast());
            // …and each variable-template specialisation it names that
            // is an object (`counter<T>` → `counter<int>`), a name of
            // that one variable — #2791.
            semantics::materialize_var_template_objects_in(
                *sub_result.tree, st, registry.root_ast());
        }
        // …and each `T a[] = {x, y}` / `int a[] = {xs...}` the pattern
        // could not bound is an array of the instance's own element
        // count ([dcl.array]/3, #2599).
        complete_array_bounds_in_instance(st, *sub_result.tree);
    }
    Instance* inst = registry.add(std::move(canonical),
                                   std::move(sub_result.tree),
                                   depth, &template_decl);
    inst->superseded_closure_decoy = mapping_binds_type_of_lambda_expression(mapping, pack_mapping, registry)
        || (outer_class_inst && in_body_of_lambda_expression(outer_class_inst->introduced_scope, registry));
    inst->awaits_variable_pick = semantics::variable_picks_without_a_verdict() != no_verdict
        || semantics::arguments_without_a_type() != no_type;
    // Stash the synth TemplateArgList so a downstream member-
    // template instantiation under this class instance can read
    // the outer args without re-deducing them — see the
    // outer-class-inst augment branch above.
    if (synth && synth->children.size() >= 2 && synth->children[1]) {
        inst->synth_args_tree = std::move(synth->children[1]);
    }
    if (spec_match.spec && spec_match.spec->template_decl_node) {
        const Node& head = *spec_match.spec->template_decl_node;
        inst->explicit_specialization = !head.children.empty()
            && head.children[0]
            && head.children[0]->kind == NodeKind::TemplateParamList
            && head.children[0]->children.empty();
    }

    // SFINAE-shape failure. Per [temp.deduct]/8, "deduction failure"
    // makes a candidate non-viable — this is *normal* template overload
    // resolution flow, not a diagnostic. Keep the instance entry so
    // `--dump-instantiations` can show the ill-formed tree under
    // `== Pruned: name ==`, but emit no stderr note: the SFINAE prune
    // is silent, like the standard requires.
    if (!sub_result.ok) {
        inst->pruned = true;
        (void)diagnostics;
        return inst;
    }

    // Expression SFINAE in a trailing return type, the same prune one
    // level up: `-> decltype(T().mem(), int())` is part of the
    // signature, so a `T` without `mem` makes this specialisation
    // non-viable rather than ill-formed. `substitute` alone can't see
    // it — the shape stays structurally well-formed, only the member
    // lookup fails — so the instance was materialised, registered
    // under the bare function name, and then WON overload resolution
    // as a concrete (non-template) candidate against the `(...)`
    // fallback. Pruning here is what removes it from the candidate
    // set; `rank_template_candidate` performs the matching check for
    // the primary so the arm can't come back on a later round. #681.
    if (inst->tree
        && (inst->tree->kind == NodeKind::FuncDef
             || inst->tree->kind == NodeKind::FuncDecl)
        && !inst->tree->children.empty()
        && inst->tree->children[0]
        && inst->tree->children[0]->kind == NodeKind::DecltypeExpr
        && inst->tree->children[0]->children.size() == 1
        && inst->tree->children[0]->children[0]) {
        const Scope* probe_scope = &st.root();
        if (Declaration* fd = st.primary_for_template_decl(&template_decl)) {
            if (fd->owning_scope) probe_scope = fd->owning_scope;
        }
        // The instance's ParamList already carries substituted
        // (concrete) types, so it can bind the decltype's references
        // to the function's own parameters directly.
        const Node* subbed_params = nullptr;
        if (inst->tree->children.size() >= 3 && inst->tree->children[2]
            && inst->tree->children[2]->kind == NodeKind::ParamList) {
            subbed_params = inst->tree->children[2].get();
        }
        if (!expression_well_formed(*inst->tree->children[0]->children[0],
                                     st, probe_scope, subbed_params)) {
            inst->pruned = true;
            return inst;
        }
    }

    // The outer scope is the same scope the original TemplateDecl
    // lived in — for this slice templates live at file scope (Root).
    // When templates appear inside a namespace, the instance should
    // land in the same namespace; deferred.
    //
    // Mirror the primary's owning scope so name resolution at instance
    // bodies (and qualified-name lookups from other instances looking
    // for *this* one) finds the new Declaration in the same namespace
    // / class the source template was declared in.
    //   - Member templates (primary in a Class scope) → instance
    //     parks under the enclosing class so member references in
    //     the body (`v` in `template<T> int mul(T x) { return v*x; }`)
    //     bind without a qualifier.
    //   - Namespace-scoped templates (`std::allocator_traits`,
    //     `std::vector`, …) → instance lands in *that* namespace, so
    //     a `using` directive (`std::`) or sibling lookups inside
    //     the namespace find the instance under its canonical name.
    //     Before this, all instances landed at root, and a
    //     QualifiedName resolver looking for `allocator_traits
    //     <allocator<int>>` from inside `vector<int>`'s body
    //     couldn't walk the std namespace chain to discover it.
    //   - Anything else (defensive) → root.
    Scope* outer = &st.root();
    if (outer_class_inst && outer_class_inst->introduced_scope) {
        // Member-template-of-class-template: park the new method
        // instance in the SUBSTITUTED class's scope so that
        // downstream `collect_functions` (in the IR phase) walks
        // it as a method of the right class instance, threading
        // `owning_class` + `this` correctly. Skipping this in
        // favour of the primary's class scope would create a
        // dangling instance with no IR class binding.
        outer = outer_class_inst->introduced_scope;
    } else if (Declaration* func_decl =
                st.primary_for_template_decl(&template_decl)) {
        if (func_decl->owning_scope
            && (func_decl->owning_scope->kind == ScopeKind::Class
                || func_decl->owning_scope->kind == ScopeKind::Namespace)) {
            outer = func_decl->owning_scope;
        }
    }

    // Rewrite the wrapped declaration's name slot to a plain NameRef
    // carrying the canonical mangled name. This serves two purposes:
    //   - The scope builder registers the Declaration under the
    //     right (mangled) name.
    //   - For specs whose source body had a TemplateId name slot
    //     (`f<int>` / `Box<int>`), collapsing it to a NameRef stops
    //     `scan_for_requests` from treating the instance's own head
    //     as a re-instantiation request and recursing forever.
    // When this is a member-template-of-class-template instance
    // routed via `outer_class_inst`, register the new method under
    // its BARE function-template name (`eb<int, int>`) inside the
    // substituted class's scope — the way a regular non-template
    // method of `V<int>` registers under its bare name. The
    // registry's `inst->name` keeps the prefix for cache uniqueness.
    // Intern the bare canonical so its storage outlives this
    // function (the AST NameRef and Declaration both hold string_view
    // into the interned text).
    const std::string_view name_for_decl = outer_class_inst
        ? st.intern(bare_canonical)
        : std::string_view(inst->name);
    auto rewrite_name = [&](std::size_t idx) {
        if (inst->tree->children.size() <= idx) return;
        Node& slot = *inst->tree->children[idx];
        if (slot.kind == NodeKind::NameRef) {
            slot.text = name_for_decl;
        } else if (slot.kind == NodeKind::TemplateId
                    || slot.kind == NodeKind::OperatorName
                    || (slot.kind == NodeKind::QualifiedName
                        && inst->tree->kind == NodeKind::ClassDecl)) {
            // Replace the original name (TemplateId for class
            // partial-spec heads, OperatorName for generic-lambda
            // `operator()`, QualifiedName for a class template defined
            // through a qualified name — #1229) with a fresh NameRef
            // carrying the canonical instance name.
            auto fresh_name = std::make_unique<Node>();
            fresh_name->kind = NodeKind::NameRef;
            fresh_name->text = name_for_decl;
            fresh_name->start_loc = slot.start_loc;
            fresh_name->end_loc = slot.end_loc;
            inst->tree->children[idx] = std::move(fresh_name);
        }
    };
    const NodeKind wk = inst->tree->kind;
    if (wk == NodeKind::FuncDef || wk == NodeKind::FuncDecl) {
        rewrite_name(1);
    } else if (wk == NodeKind::ClassDecl) {
        rewrite_name(0);
    } else if (wk == NodeKind::CtorDef || wk == NodeKind::CtorDecl) {
        // Ctor template: name slot at children[0] is the class
        // name. Leave it intact — `register_ctor_or_dtor` adds the
        // Decl under the class's bare name, and we recover the
        // matching Decl by ast_node identity below. CB-72.
        // An explicit specialisation has the arguments, `S<char>(char)`.
        NodePtr& slot = inst->tree->children[0];
        if (slot && slot->kind == NodeKind::TemplateId && !slot->children.empty()) {
            NodePtr bare = std::move(slot->children[0]);
            slot = std::move(bare);
        }
    }

    // #556: an explicit specialization of one member replaces that
    // member's substituted body before anything downstream sees it.
    inst->explicit_member_specializations.clear();
    if (!g_member_specs.empty() && synth && synth->children.size() >= 2 && inst->synth_args_tree)
        synth->children[1] = deep_copy(*inst->synth_args_tree);       // `injected` names it
    apply_member_specializations(st, template_decl, outer_class_inst != nullptr,
                                 inst->name, bare_canonical, injected, inst->tree,
                                 inst->explicit_member_specializations);

    register_declaration(st, *inst->tree, outer);
    if (Scope* const body = st.scope_for(inst->tree.get())) {
        const Declaration* const primary = st.primary_for_template_decl(&template_decl);
        body->is_shared_instance = !of_one_unit(primary);
        // A friend defined in a class belongs to the namespace, and its names are looked up from the class
        // ([class.friend]/7), as those of a friend that is no template (scope_builder.cpp).
        const Scope* const head = primary && primary->declared_as_friend ? st.scope_for(&template_decl) : nullptr;
        if (wk == NodeKind::FuncDef && head && head->parent && head->parent->kind == ScopeKind::Class && body->parent) {
            std::vector<Scope*>& siblings = body->parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), body), siblings.end());
            body->parent = head->parent;
            head->parent->children.push_back(body);
        }
    }

    // Recover the freshly-added Declaration so the Instance has a
    // back-pointer. find_direct returns the per-name overload set;
    // the last entry is the one we just added. Look up under the
    // registered name (bare for outer-class-inst, full canonical
    // otherwise).
    // For ctor templates, the substituted CtorDef registers under
    // the class's bare name (e.g. "refwrap"), not under the
    // canonical instance name. Locate by ast_node match within the
    // class scope's bucket for the class name. CB-72.
    if (!inst->decl
        && (wk == NodeKind::CtorDef || wk == NodeKind::CtorDecl)
        && !inst->tree->children.empty()
        && inst->tree->children[0]
        && inst->tree->children[0]->kind == NodeKind::NameRef) {
        const std::string_view ctor_name = inst->tree->children[0]->text;
        if (const auto* hit = outer->find_direct(ctor_name)) {
            for (Declaration* d : *hit) {
                if (d && d->ast_node == inst->tree.get()) {
                    inst->decl = d;
                    d->is_specialization = true;
                    d->specialization_of =
                        st.primary_for_template_decl(&template_decl);
                    break;
                }
            }
        }
    }
    if (const auto* hit = outer->find_direct(name_for_decl);
            hit && !hit->empty()) {
        inst->decl = hit->back();
        // Mark the instance Decl as a specialization so the slice-7
        // overload picker can prefer user-written concrete decls
        // over auto-generated ones on a tie.
        inst->decl->is_specialization = true;
        // Back-pointer to the primary template Declaration. C++26
        // reflection's `template_of(^^Spec)` reads this to recover
        // the primary — without it, the Tier 12 fold returns the
        // spec itself and `template_of(substitute(^^Tmpl,…)) ==
        // ^^Tmpl` fails at runtime. Resolved through the same
        // `template_ast_to_primary_` map the spec-matcher above uses.
        Declaration* primary_dd =
            st.primary_for_template_decl(&template_decl);
        inst->decl->specialization_of = primary_dd;
        // CB-211: register the instance in a side table keyed by
        // primary. Used by ADL to walk hidden-friend declarations
        // whose param types depend on the class template's params
        // (the CRTP-injected `operator|` pattern). The partial-
        // spec picker keeps consulting only `specializations_of`,
        // which doesn't include implicit instances.
        if (primary_dd) {
            st.register_instance(primary_dd, inst->decl);
        }
    }

    // w85 — [dcl.fct.spec]/4, [temp.spec.general]: a specialisation
    // of an `explicit` member function template (a constructor or a
    // conversion function) is itself explicit. `inst->tree` is the
    // WRAPPED declaration (`template_wrapped_decl` peels the
    // `DeclModifierList`), so `register_declaration` above never saw the
    // `explicit` keyword and the specialisation's Declaration came out
    // converting: once `std::string_view c = "ab";` had materialised
    // `basic_string_view(R&&) [R = const char(&)[3]]`, every later
    // [over.match.copy] reader (`converting_ctor_accepts`) found TWO
    // equally good one-argument constructors for a `const char*` and
    // answered "ambiguous" — `k ? sv : "?"` lost its [expr.cond]/4.3
    // composite type and `os << (k ? sv : "?")` became a built-in shift.
    // Plain explicit inherits the primary's verdict. A dependent
    // explicit(condition), however, must be evaluated after substituting
    // this specialization's arguments (#2021), by the same evaluator.
    if (inst->decl && inst->decl->specialization_of) {
        inst->decl->is_explicit = template_specialization_is_explicit(template_decl,
            inst->decl->specialization_of->is_explicit, effective_mapping,
            combined_pack, st, inst->decl->owning_scope, nullptr, &inst->explicit_condition);
    }

    // [dcl.constexpr]/1, [temp.spec.general] — likewise a specialisation
    // of a `constexpr` / `consteval` function template is itself
    // constexpr / consteval. Same peel as above: the keyword sits on the
    // pattern's `DeclModifierList`, which `inst->tree` no longer carries
    // (constructor templates included: `template<class U> constexpr
    // duration(const duration<U, P>&)`),
    // so read it off the TemplateDecl (and off the primary's Declaration
    // when the scope builder hoisted it there). The lowerer stamps
    // `Function::is_constexpr` from this (`collect_one_function`).
    if (inst->decl && inst->tree
        && (inst->tree->kind == NodeKind::FuncDef
            || inst->tree->kind == NodeKind::FuncDecl
            || inst->tree->kind == NodeKind::CtorDef
            || inst->tree->kind == NodeKind::CtorDecl)) {
        bool cx = inst->decl->specialization_of
                  && inst->decl->specialization_of->is_constexpr;
        bool ce = inst->decl->specialization_of
                  && inst->decl->specialization_of->is_consteval;
        for (const auto& tc : template_decl.children) {
            for (const Node* m = tc.get();
                 m && m->kind == NodeKind::DeclModifierList;
                 m = m->children.empty() ? nullptr
                                         : m->children.back().get()) {
                for (const auto& kw : m->children) {
                    if (!kw || kw->kind != NodeKind::TokenKw) continue;
                    if (kw->keyword_id == KeywordId::Constexpr) cx = true;
                    if (kw->keyword_id == KeywordId::Consteval) ce = true;
                }
            }
        }
        if (cx) inst->decl->is_constexpr = true;
        if (ce) inst->decl->is_consteval = true;
    }

    // #1940 — [temp.dep]/3: record, per instance BaseSpec, that the
    // pattern's base-specifier was DEPENDENT (see
    // `record_dependent_base_specs`). The pattern is the body actually
    // substituted (`local_body`: the matched partial specialisation's
    // or the primary's, BEFORE substitution expanded its base packs),
    // never `template_decl` itself — a partial specialisation's bases
    // are not the primary's.
    if (wk == NodeKind::ClassDecl && local_body
        && local_body->kind == NodeKind::ClassDecl && inst->tree
        && inst->tree->kind == NodeKind::ClassDecl) {
        record_dependent_base_specs(*local_body, *inst->tree, st);
    }

    // Expose the instance under the bare template name too so an
    // `f(x)` call (which looks up `f`, not `f<int>`) finds the
    // deduced specialization in its candidate set. The alias Decl
    // shares the instance's `ast_node` so dedup-by-ast_node logic
    // in the picker still works.
    const Node& wrapped_orig = *template_decl.children[1];
    std::string_view bare_name;
    if (wrapped_orig.kind == NodeKind::FuncDef
        || wrapped_orig.kind == NodeKind::FuncDecl) {
        if (wrapped_orig.children.size() >= 2
            && wrapped_orig.children[1]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[1]->text;
        }
    } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
        if (!wrapped_orig.children.empty()
            && wrapped_orig.children[0]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[0]->text;
        }
    }
    const auto own_the_arguments = [&] {
        if (inst->spec_args_owned) return;
        NodePtr args_owner = synth_template_id(template_decl, mapping,
                                                st, pack_mapping);
        if (args_owner
            && args_owner->kind == NodeKind::TemplateId
            && args_owner->children.size() >= 2
            && args_owner->children[1]
            && args_owner->children[1]->kind
                  == NodeKind::TemplateArgList) {
            inst->spec_args_owned =
                std::move(args_owner->children[1]);
        }
    };
    if (!bare_name.empty() && bare_name != std::string_view(inst->name)) {
        DeclKind dk = DeclKind::Variable;
        if (wrapped_orig.kind == NodeKind::FuncDef
            || wrapped_orig.kind == NodeKind::FuncDecl) {
            dk = DeclKind::Function;
        } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
            dk = DeclKind::Type;
        }
        Declaration* alias = st.make_declaration(bare_name, dk,
                                                 outer, inst->tree.get());
        alias->is_specialization = true;
        // Same back-pointer to the primary template that the
        // canonical-name spec carries. Reflection's `template_of`
        // walks `specialization_of` to recover the primary, so the
        // alias (returned by `instantiate_on_demand` for class
        // templates) must thread it too.
        alias->specialization_of =
            st.primary_for_template_decl(&template_decl);
        // CB-200 — pin a synthesised TemplateArgList onto both
        // the mangled spec (when caller resolved it via the
        // `outer->find_direct(name_for_decl)` lookup above) and
        // the bare-name alias. The picker's `spec_args_match`
        // filter compares this against the call site's `<…>` to
        // accept/drop the spec — without it, the alias (whose
        // bare-name lookup is what unqualified `any_cast<int>(b)`
        // surfaces) sails through the filter regardless of args
        // and the wrong-T instance gets picked. Built fresh via
        // `synth_template_id`: the local `synth` (if any) has its
        // children moved into the new instance tree by now.
        own_the_arguments();
        if (inst->spec_args_owned) {
            alias->specialization_args = inst->spec_args_owned.get();
            if (inst->decl
                && !inst->decl->specialization_args) {
                inst->decl->specialization_args =
                    inst->spec_args_owned.get();
            }
        }
        alias->location = inst->tree->start_loc;
        inst->bare_name_alias = alias;
    }
    // Of `template <typename T> requires (C) struct S` the second child is
    // the constraint. `S<int>` is found by its arguments too where there is
    // no scope to look its name up in (`find_instance_structural`).
    if (wrapped_orig.kind == NodeKind::RequiresClause && inst->decl
        && !inst->decl->specialization_args
        && inst->tree->kind == NodeKind::ClassDecl) {
        own_the_arguments();
        inst->decl->specialization_args = inst->spec_args_owned.get();
    }

    // Resolve any Ambiguous and re-mark dependent inside the instance.
    // Usually a no-op (substituted args are concrete) but matters when
    // the args themselves contained dependent shapes the outer
    // template's resolver hadn't seen.
    resolve_ambiguous(st, *inst->tree);
    // #2729 — a `decltype` the PATTERN stamped dependent arrives here
    // still stamped, its operand still pinned to the pattern's
    // declaration, so the substituted-body reductions above
    // (`reduce_typename_member_aliases_in_template_args`,
    // `fold_nttp_args_in_instance_body`) refused every argument that
    // holds one (`args_are_concrete`). The re-mark below re-pins the
    // operand to this instance's own declaration and re-decides the
    // stamp; the same two reductions then get their turn on exactly
    // those arguments — `Rc<decltype(y)>::type` reduced through the
    // instance's `const int y`, `BTag<__is_same(decltype(u), int)>`
    // folded to `BTag<true>` before the next round keys it.
    // In the closure made for one instance of a template the parameter `a` of
    // the operator() is bound to nothing before the re-mark, and `decltype(a)`
    // has no stamp.
    std::function<bool(const Node&)> names_unbound =
        [&](const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef && !n.resolved_decl) return true;
        for (const auto& c : n.children) {
            if (c && names_unbound(*c)) return true;
        }
        return false;
    };
    std::function<bool(const Node&)> has_dependent_decltype =
        [&](const Node& n) -> bool {
        if (n.kind == NodeKind::DecltypeExpr
            && (n.is_dependent || names_unbound(n))) return true;
        for (const auto& c : n.children) {
            if (c && has_dependent_decltype(*c)) return true;
        }
        return false;
    };
    const bool redo_arg_reductions = has_dependent_decltype(*inst->tree);
    const long still_no_verdict = semantics::variable_picks_without_a_verdict();
    const long still_no_type = semantics::arguments_without_a_type();
    const std::size_t member_reads = st.member_variable_template_reads;
    std::optional<semantics::ClosuresAreOfThePattern> closures(std::in_place);
    mark_dependent_names(st, *inst->tree);
    const ClassInstancesForLayout sizes(registry, diagnostics);
    if (redo_arg_reductions) {
        reduce_typename_member_aliases_in_template_args(*inst->tree, st);
        if (registry.root_ast()) {
            fold_nttp_args_in_instance_body(*inst->tree, st,
                                            registry.root_ast());
            semantics::materialize_var_template_objects_in(   // #2791
                *inst->tree, st, registry.root_ast());
        }
    }
    // `x.template vt<4>` has just become a name (#3128); `T::template vt<4>`
    // names a class now, and a deduced return type is asked next.
    if (registry.root_ast()
        && (st.member_variable_template_reads != member_reads
            || (!st.member_variable_template_names.empty()
                && names_member_variable_template(*inst->tree, st)))) {
        semantics::fold_variable_templates_in(
            *inst->tree, {registry.root_ast()}, &st);
    }
    // #3337 — `vt<long>` in this instance of `R` names the member variable
    // template's specialisation placed in THIS class (`template <> template
    // <> constexpr int R<int>::vt<long> = 7;`), so it is read now that the
    // class is registered and its names are bound to its own members.
    // Likewise its object: `b<int> = 1` in a member function of `H<char>`
    // writes the one that `H<char>` has.
    if ((g_member_variable_specs || !st.member_variable_template_names.empty())
        && registry.root_ast()) {
        semantics::materialize_var_template_objects_in(
            *inst->tree, st, registry.root_ast(), g_member_variable_specs);
    }

    semantics::apply_ctad_in_instance(st, *inst->tree);

    // #1186 (C-3b) — fold this instance's NON-TYPE template arguments
    // to their values BEFORE its body is scanned for requests. The
    // primary's body ran through the same folder once, in
    // run_pipeline's `fold_template_arg_constants` STEP; an instance
    // body is a fresh tree that pass never saw, and inside it a name
    // like `Arr<n>` (`static constexpr int n = sizeof(T);`) has just
    // been re-resolved above to THIS instance's member, whose
    // initializer is now `sizeof(char)`. Without the fold every
    // instance of the enclosing template files the same key `Arr<n>`
    // — one instance for two values, and since C-1b the second one
    // silently runs the first's body. [temp.type]/1: the identity of
    // a non-type argument is its VALUE, and the name is only a
    // stand-in for it. ONE folder serves both sides.
    if (registry.root_ast()) {
        name_decltypes_of_constant_members(*inst->tree, st);
        fold_per_instance_member_args(*inst->tree, st, registry.root_ast());
    }
    {
        const semantics::ArgumentsWrittenIn body(nullptr);
        semantics::fold_template_arg_constants(*inst->tree, st);
    }
    inst->awaits_variable_pick |= semantics::variable_picks_without_a_verdict() != still_no_verdict
        || semantics::arguments_without_a_type() != still_no_type;
    semantics::decide_explicit_conditions(*inst->tree, st);

    // C++20 pack-capture lambdas — per-instance closure synthesis.
    // The original closure class lives at root with no fields (we
    // didn't know N at lower-lambdas time). After this substitution
    // the `[xs...]` Capture has expanded to a Capture node with N
    // NameRef children (each pointing at a function param of this
    // instance). The LambdaExpr's body is similarly expanded. We
    // now synthesize a per-instance closure class with N concrete
    // fields, repoint the body's NameRefs at those fields, and
    // retag the LambdaExpr.
    // The pattern the dependence detector reads is the one this
    // instance was SUBSTITUTED FROM: the primary's TemplateDecl, or —
    // when a partial specialisation matched — the spec's own body
    // (`body_source`), whose lambdas `lower_lambdas` tagged separately.
    // Reading the primary there found no lambda with the spec's tag, and
    // a dependent lambda in a partial-spec member kept the primary
    // closure (`sizeof: type unresolved`).
    synthesize_pack_capture_closures(
        st, *inst->tree, spec_match.spec ? body_source : &template_decl);
    closures.reset();
    // `Same<decltype(k), T>` in the body of `[k]`, or `Same<decltype(a), T>` in
    // the one of `[k](auto a)`: the type is known since the member is typed and
    // `a` is bound to this instance's parameter.
    // `same<R, int>` after `using R = T;` waits in the same way: `R` is bound now.
    if (registry.root_ast()
        && (has_decltype_template_argument(*inst->tree, false) || has_variable_template_id_over_local_names(*inst->tree)))
        semantics::fold_variable_templates_in(*inst->tree, {registry.root_ast()}, &st);

    return inst;
}

}  // namespace instantiate_internal
