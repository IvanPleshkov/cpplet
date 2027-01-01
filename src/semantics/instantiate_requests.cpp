// Instances of templates: which instances does a tree ask for (`scan_for_requests`), the templates by
// name, and the classes that a `decltype` or a constraint needs.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"
#include "semantics/constraint_values.h"
#include "semantics/deferred_members.h"
#include "semantics/waiting_arm.h"

namespace instantiate_internal {

// Pull the template-name from a TemplateId's first child.
std::string_view template_name_of(const Node& template_id) {
    if (template_id.children.empty()) return {};
    const Node& head = *template_id.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

// Walk `n`, indexing every TemplateDecl by the wrapped declaration's
// name. The map points at the TemplateDecl node so we can recover
// both the parameter list and the wrapped decl.
// True when a class-template's wrapped ClassDecl carries a definition
// (a ClassBody child). The forward-decl variant `template<class T>
// class X;` is body-less and only useful for breaking circular
// references; substituting it produces an empty ClassDecl with no
// methods, so the instance materialiser swaps in the body-bearing
// sibling at substitution time instead.
bool class_template_has_body(const Node& wrapped) {
    if (wrapped.kind != NodeKind::ClassDecl) return true;
    for (const auto& c : wrapped.children) {
        if (c && c->kind == NodeKind::ClassBody) return true;
    }
    return false;
}

// The name node of a class template's ClassDecl: its NameRef head,
// or — #1229 — the leaf of a QUALIFIED head (`template<class U> struct
// ns::Q { … };`) that scope building joined to the template its owner
// declares: the head is pinned to that Declaration, and this ClassDecl
// is its definition. Such a definition is filed, keyed and spelled by
// its leaf name, exactly as the unqualified redefinition inside the
// owner is, so the body-bearing definition beats the body-less forward
// declaration (CB-119). Null for any other shape.
const Node* class_template_name_node(const Node& wrapped) {
    if (wrapped.kind != NodeKind::ClassDecl || wrapped.children.empty()
        || !wrapped.children[0]) {
        return nullptr;
    }
    const Node& head = *wrapped.children[0];
    if (head.kind == NodeKind::NameRef) return &head;
    if (head.kind != NodeKind::QualifiedName || head.children.empty()) {
        return nullptr;
    }
    const Node* leaf = head.children.back().get();
    const Declaration* d = head.resolved_decl;
    if (leaf && leaf->kind == NodeKind::NameRef && d && d->is_template
        && d->ast_node == &wrapped && d->name == leaf->text) {
        return leaf;
    }
    return nullptr;
}

// Name of the declaration a TemplateDecl wraps — the key both
// `collect_templates` and the namespaced index below use.
std::string_view template_decl_name(const Node& wrapped) {
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2
            && wrapped.children[1]->kind == NodeKind::NameRef) {
            return wrapped.children[1]->text;
        }
    } else if (const Node* name = class_template_name_node(wrapped)) {
        return name->text;
    }
    return {};
}

namespace {

// `template <class U> friend class S;`
bool befriends_class_template(const Node& template_decl) {
    const Node* const wrapped = template_wrapped_decl(template_decl);
    if (!wrapped || wrapped->kind != NodeKind::ClassDecl || class_template_has_body(*wrapped)) return false;
    const Node* const list = template_decl.children[1].get();
    return list && list->kind == NodeKind::DeclModifierList
        && std::any_of(list->children.begin(), list->children.end(), [](const NodePtr& c) {
               return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Friend;
           });
}

}  // namespace

// #742: every FUNCTION template declaration per bare name. `out` in
// `collect_templates` keeps ONE declaration per name, which is right
// for class templates but erases function-template overloads; the
// request scanner consults this index to follow the picker's pin to
// the arm it actually chose. Rebuilt at the start of every
// `instantiate_all` alongside `out`.
std::unordered_map<std::string_view, std::vector<const Node*>> g_fn_overloads;

void collect_templates(const Node& n,
                        std::unordered_map<std::string_view, const Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped_p = template_wrapped_decl(n);
        if (!wrapped_p) {
            for (const auto& c : n.children) collect_templates(*c, out);
            return;
        }
        const Node& wrapped = *wrapped_p;
        std::string_view nm = template_decl_name(wrapped);
        // `template <class U> friend class S;` declares no template of the class it stands in: an
        // `S<int>` of that class is one of the `S` around it.
        if (befriends_class_template(n)) nm = {};
        if (!nm.empty() && (wrapped.kind == NodeKind::FuncDef
                            || wrapped.kind == NodeKind::FuncDecl)) {
            auto& arms = g_fn_overloads[nm];
            if (std::find(arms.begin(), arms.end(), &n) == arms.end()) {
                arms.push_back(&n);
            }
        }
        // Prefer body-bearing class templates over forward declarations.
        // `template<class T, class A> class deque;` (forward decl)
        // shouldn't beat `template<class T, class A = allocator<T>>
        // class deque { ... };` (the definition) — the forward decl
        // has no ClassBody, so `materialize_one` would deep-copy an
        // empty class and downstream member-call lookups on
        // `deque<T>` would all miss. CB-119.
        if (!nm.empty()) {
            auto class_has_body = [](const Node* w) {
                if (!w || w->kind != NodeKind::ClassDecl) return false;
                for (const auto& c : w->children) {
                    if (c && c->kind == NodeKind::ClassBody) return true;
                }
                return false;
            };
            auto existing = out.find(nm);
            if (existing == out.end()) {
                out[nm] = &n;
            } else if (class_has_body(wrapped_p)
                       && !class_has_body(
                              template_wrapped_decl(*existing->second))) {
                out[nm] = &n;
            }
        }
    }
    for (const auto& c : n.children) collect_templates(*c, out);
}

// time3 — the namespace-scope shape of `n`: every declaration in its
// child list and, recursively, in each namespace's (`decls`), and the
// TemplateDecls among them (`template_decls`). A few thousand nodes on
// src/compiler.cpp, against the ~186 K a full `collect_templates` walks.
// It is a partial safety net, not the reason the cache is correct: it
// catches a namespace-scope ADDITION and nothing else (not a template
// inside an `extern "C++"` block, a class body or a function body, nor a
// same-count swap such as a forward declaration replaced by a definition).
// The cache is correct because nothing writes a TemplateDecl into the
// root between two drains of one lowering — the late loop's callers
// append to INSTANCE trees, and `set_root_ast` (the first statement of
// `instantiate_all`) drops the cache before every new lowering (time3
// review, 2026-09-26).
void root_template_shape(const Node& n, std::size_t& decls,
                                std::size_t& template_decls) {
    for (const auto& c : n.children) {
        if (!c) continue;
        ++decls;
        if (c->kind == NodeKind::TemplateDecl) ++template_decls;
        if (c->kind == NodeKind::NamespaceDecl
            || c->kind == NodeKind::NamespaceBody) {
            root_template_shape(*c, decls, template_decls);
        }
    }
}

namespace {

void collect_namespaced_templates(const Node& n, const std::string& prefix,
                                   std::vector<NamespacedTemplate>& out) {
    if (n.kind == NodeKind::NamespaceDecl) {
        std::string inner = prefix;
        if (!n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef
            && !n.children[0]->text.empty()) {
            if (!inner.empty()) inner += "::";
            inner.append(n.children[0]->text.data(), n.children[0]->text.size());
        }
        for (const auto& c : n.children) {
            if (c) collect_namespaced_templates(*c, inner, out);
        }
        return;
    }
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped = template_wrapped_decl(n);
        // A qualified head (#1229) is filed by its leaf name, but the
        // enclosing NamespaceDecls are not its namespace: leave it to
        // the head's pin (`pinned_namespace_template`).
        if (wrapped && wrapped->kind == NodeKind::ClassDecl
            && class_template_has_body(*wrapped)
            && !wrapped->children.empty() && wrapped->children[0]
            && wrapped->children[0]->kind == NodeKind::NameRef) {
            const std::string_view nm = template_decl_name(*wrapped);
            if (!nm.empty()) out.push_back({nm, prefix, &n});
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_namespaced_templates(*c, prefix, out);
    }
}

}  // namespace

NsTemplateIndex build_ns_template_index(const Node& root) {
    NsTemplateIndex idx;
    collect_namespaced_templates(root, std::string(), idx.entries);
    for (std::size_t i = 0; i < idx.entries.size(); ++i) {
        for (std::size_t j = i + 1; j < idx.entries.size(); ++j) {
            if (idx.entries[i].name == idx.entries[j].name
                && idx.entries[i].prefix != idx.entries[j].prefix) {
                idx.ambiguous.insert(idx.entries[i].name);
                break;
            }
        }
    }
    return idx;
}

// Set for the duration of `instantiate_all`. A parameter would have
// to thread through every recursive `scan_for_requests` call and
// every on-demand entry point; the pass is single-threaded per
// compilation and the pointer is restored on the way out.
thread_local const NsTemplateIndex* g_ns_templates = nullptr;

bool template_name_is_ambiguous(std::string_view nm) {
    return g_ns_templates && g_ns_templates->ambiguous.count(nm) != 0;
}

// Namespace path a template was declared in, or empty when it is
// unknown / global.
std::string namespace_prefix_of(const Node* decl) {
    if (!g_ns_templates || !decl) return {};
    for (const auto& e : g_ns_templates->entries) {
        if (e.decl == decl) return e.prefix;
    }
    return {};
}

namespace {

// The qualifier written at a use site: `B::X` -> "B", `N::M::X` ->
// "N::M". Empty when the head is unqualified or carries a shape
// (nested TemplateId) this cheap join can't spell.
bool use_site_qualifier(const Node& head, std::string& out) {
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) {
        return false;
    }
    for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
        const Node* c = head.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return false;
        if (i) out += "::";
        out.append(c->text.data(), c->text.size());
    }
    return !out.empty();
}

// Pick the declaration a qualified TemplateId head names, when the
// bare name is ambiguous. Returns null to leave the existing
// bare-name behaviour untouched.
const Node* pick_namespaced_template(const Node& head, std::string_view nm) {
    if (!template_name_is_ambiguous(nm)) return nullptr;
    std::string qual;
    if (!use_site_qualifier(head, qual)) return nullptr;
    const Node* suffix_hit = nullptr;
    for (const auto& e : g_ns_templates->entries) {
        if (e.name != nm) continue;
        if (e.prefix == qual) return e.decl;
        // `B::X` written from inside namespace `N` names `N::B::X`.
        if (e.prefix.size() > qual.size() + 2
            && e.prefix.compare(e.prefix.size() - qual.size(), qual.size(),
                                 qual) == 0
            && e.prefix.compare(e.prefix.size() - qual.size() - 2, 2, "::")
                 == 0) {
            suffix_hit = e.decl;
        }
    }
    return suffix_hit;
}

}  // namespace

// Collect alias-template declarations keyed by the alias name.
// Used by `scan_for_requests` to expand `bool_constant<false>` ->
// `integral_constant<bool, false>` so the underlying class instance
// gets queued for materialisation. Without this, alias chains that
// land on a class template (`true_type` / `false_type` /
// `unwrap_reference_t<…>`) end up with the class instance
// missing from the registry and lower-time member lookups
// (`false_type::value`) fail with "qualified-name: unresolved".
void collect_alias_templates(const Node& n,
                              std::unordered_map<std::string_view, const Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped_p = template_wrapped_decl(n);
        if (wrapped_p && wrapped_p->kind == NodeKind::UsingAliasDecl
            && !wrapped_p->children.empty()
            && wrapped_p->children[0]->kind == NodeKind::NameRef) {
            std::string_view nm = wrapped_p->children[0]->text;
            if (!nm.empty() && out.find(nm) == out.end()) {
                out[nm] = &n;
            }
        }
    }
    for (const auto& c : n.children) collect_alias_templates(*c, out);
}

namespace {

using TemplatesByName = std::unordered_map<std::string_view, const Node*>;

// The class template `S` that the path `Q<char>::S` names, when the bare name finds
// that of another class in `templates`, or in `local` first; null otherwise.
const Node* member_template_of(const Node& path, const TemplatesByName& templates,
                               const TemplatesByName* local, SymbolTable& st) {
    if (path.kind != NodeKind::QualifiedName || path.children.size() < 2 || !path.children.back()
        || path.children.back()->kind != NodeKind::NameRef) return nullptr;
    const std::string_view name = path.children.back()->text;
    const Node* by_name = nullptr;
    if (const auto it = templates.find(name); it != templates.end()) by_name = it->second;
    if (local)
        if (const auto it = local->find(name); it != local->end()) by_name = it->second;
    if (!by_name) return nullptr;
    const Declaration* const named = type_of_instance(path, st);
    const Node* const own = named && !named->is_specialization ? named->template_decl_node.get() : nullptr;
    // The copy in an instance of `Q` has the place of its pattern.
    return own && (own->start_loc.line != by_name->start_loc.line
                   || own->start_loc.column != by_name->start_loc.column) ? own : nullptr;
}

// The same for `S<int>` at `i` of the path `Q<char>::S<int>::t`.
const Node* member_template_at(const Node& path, std::size_t i, const TemplatesByName& templates,
                               const TemplatesByName* local, SymbolTable& st) {
    const Node* const id = path.children[i].get();
    if (path.kind != NodeKind::QualifiedName || i == 0 || !id || id->kind != NodeKind::TemplateId
        || id->children.size() < 2 || !id->children[0] || !id->children[1]
        || id->children[0]->kind != NodeKind::NameRef) return nullptr;
    Node head;
    head.kind = NodeKind::QualifiedName;
    for (std::size_t k = 0; k < i; ++k) {
        if (!path.children[k]) return nullptr;
        head.children.push_back(deep_copy(*path.children[k]));
    }
    head.children.push_back(deep_copy(*id->children[0]));
    return member_template_of(head, templates, local, st);
}

// Gives that `S<int>` the default arguments of its template `own`, which may name
// the parameters of the class before it.
void fill_defaults_in_path(const Node& path, std::size_t i, const Node& own, SymbolTable& st) {
    const Node& part = *path.children[i];
    if (is_default_filled(part)) return;
    auto id = std::make_unique<Node>();
    id->kind = NodeKind::TemplateId;
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::QualifiedName;
    for (std::size_t k = 0; k < i; ++k) head->children.push_back(deep_copy(*path.children[k]));
    head->children.push_back(deep_copy(*part.children[0]));
    id->children.push_back(std::move(head));
    id->children.push_back(deep_copy(*part.children[1]));
    DefaultFillScratch scratch{id.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(own, *id, mapping, packs, st)) return;
    Node& args = const_cast<Node&>(*part.children[1]);
    auto& filled = id->children[1]->children;
    for (std::size_t k = args.children.size(); k < filled.size(); ++k) {
        args.children.push_back(std::move(filled[k]));
        args.live_ticket_.edited();
    }
    default_filled_tids().insert(NodeKey{&part});
}

}  // namespace

// #845 — make instance-registry keys independent of default-fill
// TIMING. `build_mapping` fills a use-site TemplateId's own missing
// defaults exactly once (CB-120), but a NESTED user-written TID inside
// the outer's argument list (`V<V<int>>` with `V`'s trailing `U =
// A<T>`) used to be filled only when the scan later processed the
// inner's OWN request — AFTER the outer's canonical key had been
// spelled from the still-unfilled shape. Every later respelling of the
// outer type (substituted bodies, member-receiver lookups, CB-214's
// outer_use_site probe) then produced a longer spelling, missed the
// registry, and materialised a TWIN instance of the same class — the
// `vector<vector<T>>::operator=` Placeholder cluster.
//
// Pre-filling the nested TIDs depth-first right before the outer's
// build_mapping makes the FIRST spelling and every later one agree by
// construction. The CB-120 marker guards keep this idempotent, and
// default-DERIVED subtrees (mark_default_filled'd by the fill itself)
// are skipped by build_mapping exactly as before, so this cannot
// chain-fill — it only moves the fill each nested TID would receive
// anyway ahead of the outer's key spelling.
//
// Resolution: by the `templates` name map (the same map
// scan_for_requests resolves against), CROSS-CHECKED against the TID
// head's `resolved_decl` when the resolver pinned one — a nested
// template shadowed by an instance-local template must not be filled
// against the identically-named global primary.
void prefill_nested_arg_defaults(
    const Node& n,
    const std::unordered_map<std::string_view, const Node*>& templates,
    SymbolTable& st, bool in_path) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* c = n.children[i].get();
        if (!c) continue;
        const Node* const own = member_template_at(n, i, templates, nullptr, st);
        prefill_nested_arg_defaults(*c, templates, st, own != nullptr);
        if (own) fill_defaults_in_path(n, i, *own, st);
    }
    if (n.kind != NodeKind::TemplateId || in_path) return;
    if (n.children.empty() || !n.children[0]) return;
    const Node* head = n.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty()) {
        head = head->children.back().get();
    }
    if (!head || head->kind != NodeKind::NameRef) return;
    if (const Node* own = member_template_of(*n.children[0], templates, nullptr, st)) {
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        build_mapping(*own, n, mapping, packs, st);
        return;
    }
    auto it = templates.find(head->text);
    if (it == templates.end() || !it->second) return;
    if (head->resolved_decl && head->resolved_decl->ast_node) {
        const Node* pinned = head->resolved_decl->ast_node;
        if (pinned != it->second
            && pinned != template_wrapped_decl(*it->second)) {
            return;
        }
    }
    const Node* wrapped = template_wrapped_decl(*it->second);
    if (wrapped && (wrapped->kind == NodeKind::FuncDef
                    || wrapped->kind == NodeKind::FuncDecl)) return;
    SubstitutionMap fill_only;
    SubstitutionPackMap fill_only_packs;
    // Result deliberately ignored: a mismatching window returns false
    // without mutating; a matching one appends the TID's own defaults
    // under the CB-120 guards — the only effect we want here.
    build_mapping(*it->second, n, fill_only, fill_only_packs, st);
}

namespace {

// #742: the FUNCTION template a resolved use site is pinned to — the
// TemplateId itself or its head name carries the picker's
// `resolved_decl`. Null for class templates, unpinned sites, and pins
// that already point at an instance (an instance Declaration is not
// `is_template`).
const Node* pinned_function_template(const Node& tid) {
    const Declaration* d = tid.resolved_decl;
    if (!d && !tid.children.empty() && tid.children[0]) {
        const Node& head = *tid.children[0];
        if (head.kind == NodeKind::NameRef) {
            d = head.resolved_decl;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty() && head.children.back()) {
            d = head.children.back()->resolved_decl;
        }
    }
    if (!d) return nullptr;
    // The picker pins a per-use-site specialisation stub whose
    // `specialization_of` chain leads back to the arm's own
    // Declaration; walk it to the template.
    for (int hop = 0; d && hop < 8; ++hop) {
        if (d->is_template && d->template_decl_node) break;
        if (!d->specialization_of) break;
        d = d->specialization_of;
    }
    if (!d) return nullptr;
    if (d->is_template && d->template_decl_node) {
        const Node* w = template_wrapped_decl(*d->template_decl_node);
        if (w && (w->kind == NodeKind::FuncDef
                  || w->kind == NodeKind::FuncDecl)) {
            return d->template_decl_node;
        }
        return nullptr;
    }
    if (!d->ast_node || (d->ast_node->kind != NodeKind::FuncDef
                         && d->ast_node->kind != NodeKind::FuncDecl)) {
        return nullptr;
    }
    auto it = g_fn_overloads.find(template_decl_name(*d->ast_node));
    if (it == g_fn_overloads.end()) return nullptr;
    for (const Node* td : it->second) {
        if (template_wrapped_decl(*td) == d->ast_node) return td;
    }
    return nullptr;
}

// #1786 — [basic.def]/1: a function template's body-less forward
// declaration and its definition declare ONE template, not two
// overloads. `g_fn_overloads` lists both as arms, and the request
// scanner below — which runs before the picker has pinned anything —
// takes the first arm whose signature survives the explicit arguments:
// the forward declaration, collected first. An explicit instantiation
// `template int tw<int>(int);` behind `template <class T> T tw(T);`
// therefore filed `tw<int>` from the DECLARATION — a body-less
// instance the later call found under its key ("function 'tw<int>'
// has no body"). The answer is the definition, by the same collapse
// overload resolution applies to the same two declarations
// (`drop_forward_redeclarations`, the forward folds onto its
// definition) plus the return-type half of the signature that collapse
// does not compare ([temp.over.link]/4 — `function_template_definition_of`):
// `chosen` when it is not a body-less function template or no
// definition of it exists.
const Node* function_template_definition(const Node* chosen,
                                         const SymbolTable& st) {
    if (!chosen) return chosen;
    const Node* w = template_wrapped_decl(*chosen);
    if (!w || w->kind != NodeKind::FuncDecl) return chosen;
    const Declaration* cd = st.primary_for_template_decl(chosen);
    if (!cd || !cd->is_template) return chosen;
    auto it = g_fn_overloads.find(template_decl_name(*w));
    if (it == g_fn_overloads.end()) return chosen;
    for (const Node* arm : it->second) {
        if (!arm || arm == chosen) continue;
        const Node* aw = template_wrapped_decl(*arm);
        if (!aw || aw->kind != NodeKind::FuncDef) continue;
        const Declaration* ad = st.primary_for_template_decl(arm);
        if (!ad || ad->owning_scope != cd->owning_scope) continue;
        if (function_template_definition_of(cd, ad)) return arm;
    }
    return chosen;
}

}  // namespace

// #3327 — a specialisation is filed under the declaration of its primary
// it was written after (`template <class T> int h(T); template <> int
// h<int>(int) { … } template <class T> int h(T) { … }`), and the request
// carries the definition. Both declare one template ([basic.def]/1), so
// its specialisations are those of any of its declarations
// ([temp.expl.spec]/7 asks only that one precede the first use). Returns
// the earlier declaration of `definition` that has some; null when none
// provably declares the same template.
const Declaration* specialized_declaration_of(const SymbolTable& st,
                                              const Declaration& definition) {
    if (!definition.owning_scope || !definition.is_template) return nullptr;
    const auto* bucket = definition.owning_scope->find_direct(definition.name);
    if (!bucket) return nullptr;
    for (const Declaration* d : *bucket) {
        if (d && d != &definition && d->is_template
            && d->tu_local_index == definition.tu_local_index
            && !st.specializations_of(d).empty()
            && function_template_definition_of(d, &definition)) {
            return d;
        }
    }
    return nullptr;
}

// #1176 — the CLASS-template declaration a qualified TemplateId head
// is PINNED to, when that pin names a class template owned by a CLASS
// scope. `templates` is keyed by the BARE name, so two class templates
// of the same name nested in DIFFERENT classes (`Outer::Box` and
// `Other::Box`) collide there and the scanner instantiated whichever
// was collected first: `Other::Box<int*>` was filed under the FIRST
// owner's key (`Outer::Box<int*, eq<void>>`), so its member template's
// receiver lookup missed and every member reference lowered to a
// Placeholder. #357's `pick_namespaced_template` cannot see this — it
// follows a NAMESPACE qualifier and both owners sit in the global
// namespace. The resolver already wrote the answer on the head
// (`QualifiedName -> Box@23:5`); follow it.
//
// Deliberately narrow, so an unambiguous TU keys byte-identically:
// only a pin whose OWNER is a class scope (a namespace-scope clash
// stays #357's), never an explicit specialization (those must keep
// going through the primary), and only when the wrapped ClassDecl
// carries the same bare name. In such a TU the bare-name index holds
// the pinned template already, so following the pin changes nothing.
// #2758 — the head may be a BARE name as well: `It<false>` written
// inside `struct TV { template<bool C> struct It; … }` (a member's
// return type, and the type `auto` deduces from that member) is pinned
// to `TV::It`, while the bare-name index answered the namespace-scope
// `::It` collected first: `TV::It<false>` was materialised from `::It`'s
// body and filed under its key `It<false>`, so `v.begin().get()` ran
// `::It<false>::get` and every reader asking `TV::It<false>` missed.
const Node* pinned_class_template(const Node& tid, std::string_view nm) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName
        && head.kind != NodeKind::NameRef) {
        return nullptr;
    }
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    const Scope* own = d->owning_scope;
    if (!own || own->kind != ScopeKind::Class) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    return d->template_decl_node;
}

namespace {

// The member template `nm` of the class template before it in `B<int>::nm<..>`,
// when that is not `own`, the one the class around the use declares.
const Node* template_of_other_class(const Node& tid, std::string_view nm,
                                    const Node& own) {
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() != 2
        || !head.children[0] || head.children[0]->kind != NodeKind::TemplateId
        || head.children[0]->children.empty() || !head.children[0]->children[0]) {
        return nullptr;
    }
    const Declaration* cls = head.children[0]->children[0]->resolved_decl;
    if (!cls || cls->kind != DeclKind::Type || !cls->is_template) return nullptr;
    const Scope* body = class_scope_of(*cls);
    const auto* found = body ? body->find_direct(nm) : nullptr;
    const Declaration* member =
        found && found->size() == 1 ? found->front() : nullptr;
    if (!member || member->is_specialization || !member->template_decl_node) {
        return nullptr;
    }
    const Node& decl = *member->template_decl_node;
    const Node* w = template_wrapped_decl(decl);
    if (!w || w->kind != NodeKind::ClassDecl
        || (decl.start_loc.line == own.start_loc.line
            && decl.start_loc.column == own.start_loc.column)) {
        return nullptr;
    }
    return &decl;
}

// #1347 — the TU-LOCAL class template a TemplateId head is pinned to.
// `templates` is keyed by the BARE name across the WHOLE `--program`
// merge, so two TUs that each write `namespace { template <class T>
// struct Tok { … }; }` collide there and every request resolved to
// whichever TU was collected first. Before the head carried its
// `$tuN::` marker that collapse was invisible (one key, one instance,
// the first TU's body silently serving both — the #1136 shape one
// level up); now TU 2's use site asks for `$tu2::Tok<int>` while the
// scanner still hands `materialize_one` TU 1's declaration, which
// files `$tu1::Tok<int>` and leaves the asked-for key empty. The
// resolver already wrote the answer on the head — it is the same pin
// the `$tu2::` in the argument came from — so follow it.
//
// Deliberately narrow, exactly like #1176's class-scope sibling: only
// a pin that is TU-local (`tu_local_index != 0`, #798's stamp, which
// is set only under a multi-TU `--program`), only a NAMESPACE-scope
// class template, never an explicit specialization, and only when the
// wrapped ClassDecl carries the same bare name. A single-TU run stamps
// nothing, so its keys are byte-identical.
const Node* pinned_tu_local_template(const Node& tid, std::string_view nm) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    if (d->tu_local_index == 0) return nullptr;
    const Scope* own = d->owning_scope;
    if (!own || own->kind != ScopeKind::Namespace) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    return d->template_decl_node;
}

// #1493 part 3 — the NAMESPACE-scope class template a TemplateId head
// is pinned to, when the bare-name pick (`templates`, or #357's
// `pick_namespaced_template`) named a template of the same leaf name
// declared in a DIFFERENT namespace. #357's index only lists templates
// WITH a body, so a body-less primary completed by partial
// specializations (`namespace __t { template <class T> struct storage;
// template <class T> struct storage<T*> { … }; }` next to the same pair
// in `__v` — std/tuple's and std/variant's `storage<Head, Tail...>`)
// never made the name "ambiguous", and every `__v::storage<int*>` was
// materialised from whichever namespace was collected FIRST, although
// the resolver had already pinned the head to `__v`'s primary. The pin
// is the declaration's identity; follow it. The same bare-name pick
// also handed a namespace-scope class template's request to a
// same-named CLASS-MEMBER function template collected first
// (`vector::assign` shadowing <tuple>'s `__tuple_detail::assign<>`).
//
// Gated on a real mismatch of the OWNING scope, so a TU whose pick
// already names the pinned template — every unambiguous TU, and a
// forward declaration with its body-bearing redeclaration in the same
// namespace (CB-48 / CB-119: `templates` prefers the one with the body)
// — keys byte-identically. Within the pinned namespace the same
// preference applies: a body-bearing redeclaration beats the pinned
// forward, exactly as `collect_templates` chooses.
const Node* pinned_namespace_template(const Node& tid, std::string_view nm,
                                       const Node* chosen,
                                       const SymbolTable& st) {
    if (!chosen || tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    // Inside a user-written (partial) specialization's body the head
    // names the injected-class-name — the SPEC's own Declaration
    // (`template <class H, class... T> struct A<H, T...> { … A<T...> … }`);
    // the template it instantiates is the spec's primary.
    if (d && d->specialization_of) d = d->specialization_of;
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    if (d->template_decl_node == chosen) return nullptr;
    const Scope* own = d->owning_scope;
    // The global namespace is a distinct owner too: a pinned ::R must
    // not instantiate the first collected N::R with the same leaf name.
    if (!own || (own->kind != ScopeKind::Namespace
                 && own->kind != ScopeKind::Global)) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    const Declaration* cur = st.primary_for_template_decl(chosen);
    if (!cur || cur->owning_scope == own) return nullptr;
    if (!class_template_has_body(*w)) {
        if (const auto* siblings = own->find_direct(d->name)) {
            for (const Declaration* sib : *siblings) {
                if (!sib || sib == d || sib->is_specialization) continue;
                if (!sib->is_template || !sib->template_decl_node) continue;
                const Node* sw = template_wrapped_decl(*sib->template_decl_node);
                if (sw && sw->kind == NodeKind::ClassDecl
                    && class_template_has_body(*sw)) {
                    return sib->template_decl_node;
                }
            }
        }
    }
    return d->template_decl_node;
}

// #992 — a FUNCTION template's explicit template-argument list is a
// PREFIX, not the whole list: [temp.arg.explicit]/3 leaves every
// parameter the list does not reach to deduction from the call's
// arguments, and a trailing parameter PACK the list does not fill is
// EXTENDED by that deduction. `scan_for_requests` pre-materialises an
// explicit TemplateId by handing it straight to `build_mapping`, which
// treats the list as complete: a pack with no explicit argument binds
// to the EMPTY pack (see the "Pack absorbs the middle" loop), so
// `ha<double>(v)` against
//
//   template<class T, class... Ts> bool ha(const V<Ts...>& v);
//
// files a SECOND instance keyed `ha<double>` beside the live
// `ha<double, int, double>` the call's own deduction later files. The
// key LOOKS concrete — no dependent name in it — so the #854
// partially-concrete-key gate cannot see it, while the body it lowers
// substituted `Ts...` with nothing: every use of the pack (`V<Ts...>`,
// `tget<T, Types...>::cat`) collapses to an unexpanded/empty shape and
// lowers to a Placeholder. The instance is dead — the call sites lower
// to the live name — so it is pure over-instantiation, but the ladder
// counts its Placeholders as real debt (33 sites on cps_interp.cpp,
// #992's cluster).
//
// The non-pack shape needs no rule: `build_mapping` already REFUSES a
// short argument list whose missing trailing params carry no default
// (`return false` on `!defv`), so `g<int>(2.5)` against
// `template<class T, class U> T g(U)` never files `g<int>` — only the
// deduced `g<int, double>`.
//
// So the rule is exactly: a function template whose parameter pack is
// DEDUCIBLE — i.e. it appears in the function's own parameter types,
// which is what makes the call able to extend it — must not be
// pre-materialised from an explicit argument list. Deduction at the
// call site files the complete key. A pack that is NOT deducible
// (named only in the return type or the body, or in no signature
// position at all) cannot be extended by any call, so the explicit
// list IS complete there and the request stays: that is what keeps
// `template<class T, class... Ts> int n() { return sizeof...(Ts); }`
// called `n<int>()` working.
// [temp.deduct.type]/5 — the pack is DEDUCIBLE from a parameter type
// only where it sits in a deduced context. Round 2 of #992 (review
// run/local/992-review.md): a textual "the name occurs somewhere under
// the ParamList" also matched the nested-name-specifier of a qualified
// type (`typename W<Ts...>::type` — non-deduced, /5.1), a `decltype`
// operand (/5.2) and a pack named only in a DEFAULT ARGUMENT (not a
// parameter type at all), and the refusal then left a valid program
// with no complete instance — `sizeof...(Ts)` survived unsubstituted.
// So: walk the parameter's TYPE only; a QualifiedName contributes
// nothing (its prefix is non-deduced and its last component is a
// member name, never a pack); a `decltype` contributes nothing; an
// EXPRESSION contributes nothing unless it is the bare name of the
// pack (a non-type pack as a template argument or an array bound);
// everything else — pointer / reference / cv wrappers, template
// arguments, pack expansions, function types, member pointers —
// recurses.
bool pack_in_deduced_context(const Node& n, std::string_view name) {
    switch (n.kind) {
        case NodeKind::NameRef:
            return n.text == name;
        case NodeKind::QualifiedName:
        case NodeKind::DecltypeExpr:
            return false;
        case NodeKind::PackExpansion:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::FunctionType:
        case NodeKind::ParamList:
        case NodeKind::ParamDecl:
        case NodeKind::TemplateId:
        case NodeKind::TemplateArgList:
            for (const auto& c : n.children) {
                if (c && pack_in_deduced_context(*c, name)) return true;
            }
            return false;
        default:
            // An expression (`sizeof...(Ts)`, `Ns + 1`, a call, a cast)
            // is a non-deduced context (/5.3).
            return false;
    }
}

// True when `template_id`'s explicit argument list leaves
// `template_decl`'s FUNCTION-template parameter pack for the call to
// deduce: the pack is named in the function's own ParamList (so a call
// argument can bind it) AND the explicit list stops before it, giving
// it ZERO arguments. `build_mapping` would silently bind it to the
// EMPTY pack; deduction at the call site binds it for real.
//
// An explicit list that DOES reach the pack (`invoke_v<int, int, int>`
// against `template<class R, class... Args> R invoke_v(VBase<R,
// Args...>*, Args...)`) is left alone: the programmer spelled the pack,
// the key `build_mapping` builds is the one deduction would build, and
// the scan is the only thing that files it — refusing there loses the
// instance outright (tests/unit/tree_interp/cb142_variadic_call_via_param).
// [temp.arg.explicit]/3 does let deduction EXTEND a partially-given
// pack; that shape still files a partial key beside the deduced one and
// is named as residue in the #992 report.
bool fn_template_pack_left_to_deduction(const Node& template_decl,
                                         const Node& template_id) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.size() < 2) {
        return false;
    }
    if (template_id.children.size() < 2 || !template_id.children[1]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    if (!wrapped) return false;
    if (wrapped->kind != NodeKind::FuncDef
        && wrapped->kind != NodeKind::FuncDecl) {
        return false;
    }
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;
    // The (at most one) pack template-parameter, its index and name.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i] && params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;  // ill-formed
            pack_idx = i;
        }
    }
    if (pack_idx == SIZE_MAX) return false;
    const Node& pack = *params.children[pack_idx];
    std::string_view pack_name;
    if (pack.kind == NodeKind::TemplateTypeParam) {
        if (!pack.children.empty() && pack.children[0]
            && pack.children[0]->kind == NodeKind::NameRef) {
            pack_name = pack.children[0]->text;
        }
    } else if ((pack.kind == NodeKind::TemplateNonTypeParam
                || pack.kind == NodeKind::TemplateTemplateParam)
               && pack.children.size() >= 2 && pack.children[1]) {
        pack_name = pack.children[1]->text;
    }
    if (pack_name.empty()) return false;
    // Same arithmetic as `build_mapping`: the pack absorbs
    // args[head_count .. size - tail_count). Empty means the explicit
    // list never reached it.
    const std::size_t head_count = pack_idx;
    const std::size_t tail_count = params.children.size() - pack_idx - 1;
    if (args.children.size() < head_count + tail_count) return false;
    if (args.children.size() - tail_count > head_count) {
        return false;   // the explicit list DOES give the pack arguments
    }
    // Deducible iff the pack sits in a DEDUCED context of one of the
    // function's own parameter TYPES — the only place a call argument
    // can bind it. A ParamDecl is (type, [name], [default]): the
    // default argument is not a deduction source.
    for (const auto& c : wrapped->children) {
        if (!c || c->kind != NodeKind::ParamList) continue;
        for (const auto& pd : c->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl
                || pd->children.empty() || !pd->children[0]) {
                continue;
            }
            if (pack_in_deduced_context(*pd->children[0], pack_name)) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

// #2141 — the `decltype` operands of a (substituted) alias-template
// body; see the alias-template arm of `scan_for_requests`.
bool subtree_has_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : n.children) {
        if (c && subtree_has_decltype(*c)) return true;
    }
    return false;
}

namespace {

// #2141 — does `n` name a (non-template) type ALIAS — block, class or
// namespace scope — anywhere in it? Arm A of `scan_for_requests` (the
// decltype operands of an alias-template body) keys every request it
// finds by the arguments' spelling, and an alias NAME is exactly where
// that spelling can stay literal: `using Base = conditional_t<Const,
// const V, V>;` in a member class template's PATTERN carried by a class
// instance (std/ranges' view iterators) reads as concrete to
// `has_dependent` (the NameRef `Base` is not itself marked), so
// `iterator_t<Base>` filed `declval<Base&>` / `__begin_fn::operator()
// <Base&>` decoys — and a valid `static_assert` over the decoy's
// parameter failed. Reached in a CONCRETE instance instead, the same
// arm files the right keys, but early enough to change which route
// files the CPO's `operator()` first (std/ranges transform_pipe_size
// then left `begin` untyped under STRICT — an ordering the prefix never
// reached). So the arm expands only arguments that name no alias — the
// arguments a substitution wrote (`bp<double, double>`): one-sided, a
// skipped expansion requests exactly what the prefix requested. The
// head of a template-id is not a type alias name (an alias TEMPLATE is
// R1's: `local_decltype_alias_state`).
bool names_type_alias(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Declaration* d = n.resolved_decl;
        const Node* ad = d && !d->template_decl_node ? d->ast_node.get() : nullptr;
        if (ad && (ad->kind == NodeKind::UsingAliasDecl
                   || ad->kind == NodeKind::TypedefDecl)) {
            return true;
        }
    }
    if (n.kind == NodeKind::TemplateId) {
        return n.children.size() >= 2 && n.children[1]
               && names_type_alias(*n.children[1]);
    }
    for (const auto& c : n.children) {
        if (c && names_type_alias(*c)) return true;
    }
    return false;
}

}  // namespace

// A NON-TYPE template argument the alias substitution made concrete
// that is a compiler-intrinsic call (`nth<__variant_fun_index(T, Ts...),
// Ts...>::type` with T and Ts bound) is folded to its literal here, the
// value its slot holds, so the member reduction below can pick the
// specialisation by it (`try_reduce_alias_template_id_impl`), and the
// request scan below can key the class instance it names. Left a call,
// the pick saw no value and the alias did not reduce wherever no
// earlier pass had folded the call — in a constraint or a trait probe
// (`is_assignable_v<alias<T>&, T>`) it read as "no such type". A call
// with no answer yet stays a call.
void fold_intrinsic_template_args(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        if (n.kind == NodeKind::TemplateArgList && c->kind == NodeKind::CallExpr
            && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef
            && c->children[0]->text.substr(0, 2) == "__") {
            NodePtr folded = semantics::try_fold_intrinsic_call(*c, st);
            if (folded && (folded->kind == NodeKind::IntegerLit
                           || folded->kind == NodeKind::BoolLit)) {
                c = std::move(folded);
                continue;
            }
        }
        fold_intrinsic_template_args(*c, st);
    }
}

namespace {

// True when `type` names a member of a class template specialisation
// (`typename nth<I - 1, Tail...>::type`) or an alias template
// (`rc_t<Tail...>`) — a type the specialisation pick cannot read off
// the member's declaration alone.
bool type_names_specialisation_member(const Node& type) {
    if (type.kind == NodeKind::QualifiedName && !type.children.empty()
        && type.children[0]
        && type.children[0]->kind == NodeKind::TemplateId) {
        return true;
    }
    if (type.kind == NodeKind::TemplateId
        && template_id_names_alias_template(type)) {
        return true;
    }
    for (const auto& c : type.children) {
        if (c && type_names_specialisation_member(*c)) return true;
    }
    return false;
}

// `struct D : B<…>` — a direct base written as a template-id.
bool has_template_id_base(const Node& cls) {
    for (const auto& c : cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            if (has_template_id_base(*c)) return true;
            continue;
        }
        if (c->kind != NodeKind::BaseSpec) continue;
        for (const auto& t : c->children) {
            if (t && (t->kind == NodeKind::TemplateId
                      || (t->kind == NodeKind::QualifiedName && !t->children.empty()
                          && t->children.back()
                          && t->children.back()->kind == NodeKind::TemplateId))) {
                return true;
            }
        }
    }
    return false;
}

// True when the class template the template-id `qualifier` names —
// its primary or any of its specialisations — declares member `member`
// as a type that is itself a member of another specialisation: the
// chained trait `nth<I, Ts...>::type = typename nth<I - 1, …>::type`.
// A member written as a plain type (`remove_cv<const T>::type = T`) is
// not. One written as a specialisation itself, `using type = Y<T>;`, is one too:
// `using U = result_t<double>; U u;` is where `Y<double>` is named. #780 — and a class that declares no such member but derives from
// a class template specialisation INHERITS it (`template<class F, class...
// A> struct invoke_result : result<…> {};`): only the instance's own base
// supplies the member, so the class is needed complete too.
bool member_type_is_chained(const Node& qualifier, const Node& member,
                            const SymbolTable& st) {
    if (member.kind != NodeKind::NameRef || qualifier.children.empty()
        || !qualifier.children[0]) {
        return false;
    }
    const Node* head = qualifier.children[0].get();
    const Declaration* primary = head->resolved_decl;
    if (!primary && head->kind == NodeKind::QualifiedName
        && !head->children.empty() && head->children.back()) {
        primary = head->children.back()->resolved_decl;
    }
    if (!primary) return false;
    auto declares_chained = [&](const Node* decl) {
        if (decl && decl->kind == NodeKind::TemplateDecl) {
            decl = template_wrapped_decl(*decl);
        }
        if (!decl || decl->kind != NodeKind::ClassDecl) return false;
        bool declares = false;
        for (const auto& body : decl->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const auto& m : body->children) {
                if (!m) continue;
                const Node* name = nullptr;
                const Node* type = nullptr;
                if (m->kind == NodeKind::UsingAliasDecl
                    && m->children.size() >= 2) {
                    name = m->children[0].get();
                    type = m->children[1].get();
                } else if (m->kind == NodeKind::TypedefDecl
                           && m->children.size() >= 2) {
                    name = m->children.back().get();
                    type = m->children[0].get();
                }
                if (name && type && name->kind == NodeKind::NameRef
                    && name->text == member.text) {
                    declares = true;
                    const Node* const named = ast_helpers::peel_cv(type);
                    if (type_names_specialisation_member(*type) || named->kind == NodeKind::TemplateId
                        || (named->kind == NodeKind::QualifiedName && !named->children.empty()
                            && named->children.back() && named->children.back()->kind == NodeKind::TemplateId))
                        return true;
                }
            }
        }
        return !declares && has_template_id_base(*decl);
    };
    if (declares_chained(primary->ast_node)) return true;
    for (const Declaration* spec : st.specializations_of(primary)) {
        if (spec && declares_chained(spec->ast_node)) return true;
    }
    return false;
}

// True when every NON-TYPE argument of the class template-id `tid` is
// a value — a literal — so the request names the specialisation the
// pick chooses. An argument still spelled as an expression
// (`cond<en<long>::value, …>`, a C++03 `enum { value }` trait whose value
// the evaluation above does not trust) would key a decoy instance whose
// pick reads the primary for every argument (#2172 round 2).
bool nttp_args_are_values(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node* head = tid.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty())
        head = head->children.back().get();
    const Declaration* d = head ? head->resolved_decl : nullptr;
    const Node* tdecl = d ? d->template_decl_node.get() : nullptr;
    if (!tdecl || tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.empty() || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = tdecl->children[0]->children;
    const auto& args = tid.children[1]->children;
    std::size_t pi = 0;
    for (const auto& a : args) {
        if (!a) return false;
        if (pi >= params.size() || !params[pi]) return false;
        const Node& prm = *params[pi];
        if (prm.kind == NodeKind::TemplateNonTypeParam
            && a->kind != NodeKind::IntegerLit
            && a->kind != NodeKind::BoolLit
            && a->kind != NodeKind::CharLit) {
            return false;
        }
        if (!prm.is_pack) ++pi;
    }
    return true;
}

// Does the alias body `typename K<sz<T>::value>::t` compute a value in the
// arguments of its class, rather than pass its own parameters on
// (`typename cond<B, T, F>::type`)?
bool qualifier_computes_a_value(const Node& body) {
    const Node* tid = body.kind == NodeKind::QualifiedName && !body.children.empty()
        ? body.children[0].get() : nullptr;
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.size() < 2
        || !tid->children[1] || nttp_args_are_values(*tid)) return false;
    const Declaration* primary = class_template_primary(*tid->children[0]);
    const Node* decl = primary ? primary->template_decl_node.get() : nullptr;
    if (!decl || decl->children.empty() || !decl->children[0]) return false;
    const auto& params = decl->children[0]->children;
    const auto& args = tid->children[1]->children;
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i)
        if (args[i] && params[i] && params[i]->kind == NodeKind::TemplateNonTypeParam
            && args[i]->kind != NodeKind::NameRef && args[i]->kind != NodeKind::PackExpansion)
            return true;
    return false;
}

// The class template-ids whose member class is named in `n`: `O<long>` of
// `O<long>::In::value`.
void collect_member_class_owners(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::QualifiedName && n.children.size() >= 3)
        for (std::size_t i = 0; i + 2 < n.children.size(); ++i)
            if (n.children[i] && n.children[i]->kind == NodeKind::TemplateId)
                out.push_back(n.children[i].get());
    for (const auto& c : n.children)
        if (c) collect_member_class_owners(*c, out);
}

void collect_decltype_operands(const Node& n,
                               std::vector<const Node*>& out) {
    if (n.kind == NodeKind::DecltypeExpr) {
        out.push_back(&n);
        return;
    }
    for (const auto& c : n.children) {
        if (c) collect_decltype_operands(*c, out);
    }
}

}  // namespace

const std::unordered_set<const Node*>* g_deferred_pointee_ids = nullptr;

namespace {

std::size_t type_node_count(const Node& n) {
    std::size_t k = 1;
    for (const auto& c : n.children) {
        if (c) k += type_node_count(*c);
    }
    return k;
}

bool contains_subterm(const Node& hay, const Node& needle) {
    if (types_equal(hay, needle)) return true;
    for (const auto& c : hay.children) {
        if (c && contains_subterm(*c, needle)) return true;
    }
    return false;
}

// Does the argument list `grown` strictly grow `own`: larger, and every
// argument of `own` a sub-term of some argument of `grown`? Both are
// TemplateArgLists (or null: no).
bool template_args_grow(const Node* grown, const Node* own) {
    if (!grown || !own || grown->kind != NodeKind::TemplateArgList
        || own->kind != NodeKind::TemplateArgList || own->children.empty()) {
        return false;
    }
    std::size_t grown_size = 0;
    std::size_t own_size = 0;
    for (const auto& c : grown->children) {
        if (!c) return false;
        grown_size += type_node_count(*c);
    }
    for (const auto& a : own->children) {
        if (!a) return false;
        own_size += type_node_count(*a);
        bool found = false;
        for (const auto& c : grown->children) {
            if (contains_subterm(*c, *a)) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return grown_size > own_size;
}

// Does the argument list `next` count from `own`: `Mat<T, N - 1, M - 1>` in `Mat<T, N, M>`, every other argument the same
// and the numbers all less or all greater?
bool template_args_count(const Node* next, const Node* own, const target::TargetInfo& ti) {
    if (!next || !own || next->kind != NodeKind::TemplateArgList || own->kind != NodeKind::TemplateArgList
        || next->children.size() != own->children.size()) return false;
    int direction = 0;
    for (std::size_t k = 0; k < own->children.size(); ++k) {
        const Node* const a = next->children[k].get();
        const Node* const b = own->children[k].get();
        if (!a || !b) return false;
        if (types_equal(*a, *b)) continue;
        const NodePtr to = semantics::try_fold_constant(*a, ti), from = semantics::try_fold_constant(*b, ti);
        if (!to || !from || to->kind != NodeKind::IntegerLit || from->kind != NodeKind::IntegerLit) return false;
        if (to->int_value == from->int_value) continue;
        const int step = to->int_value < from->int_value ? -1 : 1;
        if (direction != 0 && step != direction) return false;
        direction = step;
    }
    return direction != 0;
}

thread_local bool g_some_classes_are_deferred = false;

}  // namespace

// A growing chain can still END, at an explicit or partial
// specialisation (`template<> struct P<int********> { … };`), so it is
// cut only for a template that has none: then every link is the
// primary, and the primary names a bigger link every time.
bool template_has_no_specialization(const SymbolTable& st,
                                    const Node* template_decl) {
    if (!template_decl) return false;
    const Declaration* primary = st.primary_for_template_decl(template_decl);
    if (!primary || primary->name.empty()) return false;
    return st.specializations_of(primary).empty()
        && st.qualified_specializations_named(primary->name).empty();
}

void collect_deferred_pointee_ids(const Node& tree, std::string_view self,
                                  const Node* own_args, int depth, const target::TargetInfo& ti,
                                  std::unordered_set<const Node*>& out) {
    if (tree.kind != NodeKind::ClassDecl || self.empty() || !own_args) return;
    const bool pointees = depth >= kPointeeDeferDepth;
    const auto collect_growing = [&](const auto& again, const Node& n) -> void {
        if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
            && template_name_of(n) == self
            && (template_args_grow(n.children[1].get(), own_args) || template_args_count(n.children[1].get(), own_args, ti))) {
            out.insert(&n);
            return;
        }
        for (const auto& c : n.children) {
            if (c) again(again, *c);
        }
    };
    // `P<V<T>> many() const { return P<V<T>>(*this); }`: a member function is instantiated when it is
    // used ([temp.inst]/4). One with a condition can end the chain by itself.
    const auto collect_growing_in_function = [&](const auto& again, const Node& n) -> void {
        if ((n.kind == NodeKind::IfStmt && n.keyword_id == KeywordId::Constexpr) || n.kind == NodeKind::TemplateDecl
            || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && c->kind == NodeKind::RequiresClause; })) return;
        if (n.kind == NodeKind::TemplateId) return collect_growing(collect_growing, n);
        for (const auto& c : n.children)
            if (c) again(again, *c);
    };
    for (const auto& body : tree.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            if (!m) continue;
            if (pointees && m->kind == NodeKind::TemplateDecl && m->children.size() >= 2
                && m->children[1]
                && m->children[1]->kind == NodeKind::ClassDecl
                && !m->children[1]->children.empty()
                && m->children[1]->children[0]
                && m->children[1]->children[0]->kind == NodeKind::TemplateId) {
                // #3262 — `template<class U> struct M<U, Out<Q*>>` only
                // compares the argument with a type.
                collect_growing(collect_growing,
                                *m->children[1]->children[0]);
                continue;
            }
            // `template <class U> int go(U u) const { return G<N - 1>{}.go(u); }`: its instance asks for what it names.
            if (m->kind == NodeKind::TemplateDecl && depth >= kMemberFunctionDeferDepth && m->children.size() >= 2
                && m->children[1] && (m->children[1]->kind == NodeKind::FuncDef || m->children[1]->kind == NodeKind::FuncDecl)) {
                collect_growing(collect_growing, *m->children[1]);
                continue;
            }
            const Node* const f = m->kind == NodeKind::DeclModifierList && !m->children.empty() ? m->children.back().get() : m.get();
            if (f && (f->kind == NodeKind::FuncDef || f->kind == NodeKind::FuncDecl)) {
                const std::size_t before = out.size();
                if (depth >= kMemberFunctionDeferDepth) collect_growing_in_function(collect_growing_in_function, *f);
                set_member_function_deferred(*f, out.size() != before);
                continue;
            }
            if (!pointees || m->kind != NodeKind::VarDecl || m->children.empty()
                || !m->children[0]) {
                continue;
            }
            const Node* t = m->children[0].get();
            bool under_pointer = false;
            while (t && (t->kind == NodeKind::PointerType
                         || t->kind == NodeKind::ReferenceType
                         || t->kind == NodeKind::QualifiedType)
                   && !t->children.empty()) {
                if (t->kind != NodeKind::QualifiedType) under_pointer = true;
                t = t->children[0].get();
            }
            if (under_pointer && t && t->kind == NodeKind::TemplateId
                && t->children.size() >= 2
                && template_name_of(*t) == self
                && (template_args_grow(t->children[1].get(), own_args)
                    || template_args_count(t->children[1].get(), own_args, ti))) {
                out.insert(t);
            }
        }
    }
    g_some_classes_are_deferred = g_some_classes_are_deferred || !out.empty();
}

void collect_deferred_alias_ids(const Node& cls, std::string_view self, const Node* own_args, SymbolTable& st,
                                std::unordered_set<const Node*>& out) {
    const auto grows = [&](const Node& id) {
        if (id.kind != NodeKind::TemplateId || id.children.size() < 2 || !args_are_concrete(*id.children[1])) return false;
        const Declaration* const primary = class_template_primary(*id.children[0]);
        if (!primary || !template_has_no_specialization(st, primary->template_decl_node)) return false;
        if (template_name_of(id) == self && template_args_grow(id.children[1].get(), own_args)) return true;
        // The names of the chain so far: `Mat<Mat<Mat<int>::Row>::Row>`.
        const std::string link = std::string(template_name_of(id)) + '<';
        std::string spelled;
        for (const NodePtr& a : id.children[1]->children)
            if (a && !spell_with_st(*a, spelled, st)) return false;
        int links = 0;
        for (std::size_t at = spelled.find(link); at != std::string::npos; at = spelled.find(link, at + link.size())) ++links;
        return links >= 4;
    };
    const auto collect = [&](const auto& again, const Node& n) -> void {
        if (grows(n)) {
            out.insert(&n);
            return;
        }
        for (const auto& c : n.children)
            if (c) again(again, *c);
    };
    for (const auto& body : cls.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            if (!m) continue;
            const Node* const target = ast_helpers::alias_target_of(*m);
            if (target) collect(collect, *target);
            else if (m->kind == NodeKind::ClassDecl) collect_deferred_alias_ids(*m, self, own_args, st, out);
        }
    }
}

namespace {

bool holds_node(const Node& tree, const Node& n) {
    return &tree == &n || std::any_of(tree.children.begin(), tree.children.end(),
                                      [&](const NodePtr& c) { return c && holds_node(*c, n); });
}

// Is an argument in the list `args` a variable, or an expression of one, whose type is written with a
// template parameter, or whose value depends on such a one: `constexpr int v = sizeof(a) + 1;` in
// `[](auto a)`? The parameters of `lambda`, the closure expression around `args`, are its own matter.
bool names_variable_of_dependent_type(const Node& args, int depth = 0, const Node* lambda = nullptr) {
    return std::any_of(args.children.begin(), args.children.end(), [&](const NodePtr& c) {
        if (!c) return false;
        const Declaration* const d = c->kind == NodeKind::NameRef ? c->resolved_decl : nullptr;
        const Node* const v = d && d->kind == DeclKind::Variable && !d->is_template ? d->ast_node.get() : nullptr;
        if (v && (v->kind == NodeKind::ParamDecl || v->kind == NodeKind::VarDecl) && !v->children.empty()
            && v->children[0] && !(lambda && holds_node(*lambda, *v))) {
            if (has_dependent(*v->children[0])) return true;
            if (v->kind == NodeKind::ParamDecl && type_contains_auto_anchor(*v->children[0])) return true;
            const Scope* const in = d->owning_scope;
            if (v->kind == NodeKind::VarDecl && depth < 16 && in
                && (in->kind == ScopeKind::Block || in->kind == ScopeKind::Function)
                && names_variable_of_dependent_type(*v, depth + 1)) return true;
        }
        return names_variable_of_dependent_type(*c, depth, !lambda && c->kind == NodeKind::LambdaExpr ? c.get() : lambda);
    });
}

// Does an argument in the list `args` name a variable or a parameter of a function, or a type
// `using X = decltype(v);` of one?
bool names_local_variable(const Node& args, int hops = 0) {
    const Declaration* const d = args.kind == NodeKind::NameRef ? args.resolved_decl : nullptr;
    const Scope* const in = d && !d->is_template ? d->owning_scope : nullptr;
    if (in && (in->kind == ScopeKind::Block || in->kind == ScopeKind::Function)) {
        if (d->kind == DeclKind::Variable) return true;
        const Node* const target = hops < 8 && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target && names_local_variable(*target, hops + 1)) return true;
    }
    return std::any_of(args.children.begin(), args.children.end(),
                       [&](const NodePtr& c) { return c && names_local_variable(*c, hops); });
}

const Node* decltype_alias_template_of(const Node& n, const Node** pattern);   // below

// The class of `X<char> x;`, of a base `X<char>` and of `X<char>{}` with `using X =
// decltype(make(T()));`: it may be named nowhere else. Null for another type.
const Node* class_behind_decltype_alias(const Node& n, SymbolTable& st) {
    if ((n.kind != NodeKind::VarDecl && n.kind != NodeKind::BaseSpec && n.kind != NodeKind::CallExpr)
        || n.children.empty() || !n.children[0]) return nullptr;
    const Node* const type = ast_helpers::peel_cv(n.children[0].get());
    if (!type || !decltype_alias_template_of(*type, nullptr) || !args_are_concrete(*type->children[1])) return nullptr;
    const Node* const made = type_behind_alias_template(*type, st);
    const Node* const cls = made ? ast_helpers::peel_cv(made) : nullptr;
    return cls && cls->kind == NodeKind::TemplateId && args_are_concrete(*cls) ? cls : nullptr;
}

}  // namespace

// Set by a scan that met a template-id which waits for the type of a local variable
// (`Instance::scan_waits_for_locals`).
thread_local bool g_scan_waits_for_locals = false;

// `Mk<1>::type::push`, whose `type` is an alias of `Seq<0>`: puts `Seq<0>::push` there. False while the instance that
// has the alias is not made. A member class in the path, `Outer<int>::Mid::Inner`, stays as it is written.
bool name_the_owner(Node& path, SymbolTable& st) {
    while (path.children.size() > 2 && path.children[0]->kind == NodeKind::TemplateId
           && path.children[1] && path.children[1]->kind == NodeKind::NameRef) {
        NodePtr first = std::make_unique<Node>();
        first->kind = NodeKind::QualifiedName;
        first->start_loc = path.children[0]->start_loc;
        first->end_loc = path.children[1]->end_loc;
        first->children.push_back(deep_copy(*path.children[0]));
        first->children.push_back(deep_copy(*path.children[1]));
        const Declaration* member = qualified_member_type_decl(*first, st, nullptr);
        if (!member) {   // `Range<0, 8>` of `template <int B, int E, bool One = (E - B == 1)> struct Range`
            if (NodePtr whole = complete_defaulted_template_args(*first->children[0], st.target_info())) first->children[0] = std::move(whole);
            semantics::evaluate_nttp_args_for_key_in(*first->children[0], st);
            member = qualified_member_type_decl(*first, st, nullptr);
        }
        const bool made = member != nullptr;
        const long guesses = undecided_alias_pick_count();
        // No instance yet: `M<List<int>>::rest` is read in the text of `M`, where that decides.
        NodePtr read;
        if (!made && args_are_concrete(*first)) {
            const UndecidedAliasPicksApart apart;
            read = try_reduce_qname_member(*first, st);
            if (undecided_alias_pick_count() != guesses || !read || read->kind != NodeKind::TemplateId || !tree_is_fully_reduced(*read, &st))
                read = nullptr;
        }
        if (!made && !read) {
            const Declaration* const primary = class_template_primary(*path.children[0]->children[0]);
            const Scope* const members = primary ? class_scope_of(*primary) : nullptr;
            const auto* const named = members ? members->find_direct(path.children[1]->text) : nullptr;
            member = named && named->size() == 1 ? named->front() : nullptr;
            // `template <class H, class... T> struct Un<List<H, T...>> { using rest = …; };`: a specialization has it.
            if (!member && primary && !st.specializations_of(primary).empty()) return false;
        }
        if (!read && (!member || member->kind != DeclKind::Type || member->is_template || !member->ast_node
                      || !ast_helpers::alias_target_of(*member->ast_node))) return true;
        const bool from_text = read != nullptr;
        if (from_text) first = std::move(read);
        else if (made) reduce_inferred_alias_ids(first, st);
        if (undecided_alias_pick_count() != guesses) return false;   // a guess is no owner
        const Node* const type = ast_helpers::peel_cv(first.get());
        if ((!made && !from_text) || !type || type->kind != NodeKind::TemplateId || type->children.size() < 2
            || !args_are_concrete(*type->children[1])) return type && made && type->kind == NodeKind::NameRef;
        NodePtr owner = deep_copy(*type);
        path.children.erase(path.children.begin());
        path.children[0] = std::move(owner);
        path.resolved_decl = nullptr;
        for (std::size_t i = 1; i < path.children.size(); ++i) {
            Node& name = *path.children[i];
            (name.kind == NodeKind::TemplateId && !name.children.empty() ? *name.children[0] : name).resolved_decl = nullptr;
        }
    }
    return true;
}

void scan_for_requests(const Node& n,
                       const std::unordered_map<std::string_view, const Node*>& templates,
                       int depth,
                       std::deque<Request>& queue,
                       SymbolTable& st,
                       const std::unordered_map<std::string_view, const Node*>* alias_templates,
                       std::vector<NodePtr>* expanded_storage,
                       int alias_depth,
                       const std::unordered_map<std::string_view, const Node*>* local_templates,
                       const std::unordered_set<std::string_view>* surrounding_template_names) {
    // Bound the alias-template expansion recursion so a self-
    // referential alias body (e.g.
    // `using rebind_t<P, U> = typename pointer_traits<P>::template rebind<U>;`
    // where the result type's body again expands `rebind_t<…>`)
    // doesn't unwind the host stack into operator new during the
    // substitute walk.
    // Bound the alias-template expansion recursion so a self-
    // referential alias body (e.g. pointer_traits<P>::rebind<block>
    // inside a struct whose member's type is the alias result) doesn't
    // unwind the host stack. Each level here invokes substitute →
    // walk → walk → walk through the body's full subtree (each walk
    // frame is large), so the cap is intentionally tight — a handful
    // of legitimate alias chains exist in std (decay_t,
    // common_type_t, allocator_traits) but they all collapse in 3–4
    // levels.
    constexpr int kMaxAliasDepth = 8;
    if (alias_depth > kMaxAliasDepth) return;
    if (g_deferred_pointee_ids && g_deferred_pointee_ids->count(&n)) return;
    if (n.kind == NodeKind::UsingAliasDecl && st.unnamed_aliases && st.unnamed_aliases->count(&n)) return;
    if ((n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl || n.kind == NodeKind::CtorDef
         || n.kind == NodeKind::CtorDecl) && member_is_refused(n, st)) return;
    if (const Node* const cls = alias_templates ? class_behind_decltype_alias(n, st) : nullptr)
        scan_for_requests(*cls, templates, depth, queue, st, alias_templates, expanded_storage, alias_depth + 1,
                          local_templates, surrounding_template_names);
    // CB-206 — when a TemplateId reference inside a primary class
    // template body names a template DECLARED INSIDE THAT SAME
    // primary body (e.g. `Iter<1>` in `Wrap<V>`'s alias `iterator
    // = Iter<1>` where `Iter` is `Wrap`'s nested template), skip
    // root-scan queueing — the inner template's body sees the
    // outer template's params (`V`), so substituting it with only
    // the inner mapping (`N→1`) leaves `V` dependent and produces
    // a broken `Wrap::Iter<1>` instance with `(Field val ?)`. The
    // outer template's instantiation pass will later queue the
    // same TemplateId WITH the outer substitution propagated (via
    // the local_templates path on the substituted body) and
    // produce a fully concrete `Wrap<int>::Iter<1>` instead.
    // References to EXTERNAL templates (`integral_constant<size_t,
    // 0>` in `rank<T>`'s base-spec) still queue at root scan
    // because their body is independent of the surrounding
    // template's params.
    const bool is_surrounded =
        surrounding_template_names
        && n.kind == NodeKind::TemplateId
        && n.children.size() >= 2
        && (surrounding_template_names->count(template_name_of(n))
            || (n.children[1] && semantics::holds_an_operand(*n.children[1])));
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
        && !is_surrounded) {
        const std::string_view nm = template_name_of(n);
        // CB-206: prefer a LOCAL (per-outer-instance) template
        // declaration over the global primary when the TemplateId
        // sits inside an instance body. The local template carries
        // the outer instance's substitution already applied (e.g.
        // `Wrap<int>` body's nested `Iter` template has `V→int`
        // already woven into its body), so instantiating from it
        // produces a fully-concrete inner instance. The global
        // primary lookup would substitute only the immediate args
        // and leave outer-template params dependent, yielding
        // `(Field val ?)` etc. in the IR.
        auto it = templates.end();
        if (local_templates) {
            auto lit = local_templates->find(nm);
            // `B<int>::template M<..>` in a class with an `M` of its own.
            const Node* const other = lit != local_templates->end()
                ? template_of_other_class(n, nm, *lit->second) : nullptr;
            if (other) {
                if (args_are_concrete(*n.children[1])) {
                    queue.push_back(Request{other, &n, nullptr, depth,
                                            n.children[0]->children[0].get()});
                }
                for (const auto& c : n.children) {
                    scan_for_requests(*c, templates, depth, queue, st,
                                       alias_templates, expanded_storage,
                                       alias_depth, local_templates);
                }
                return;
            }
            if (lit != local_templates->end()) {
                it = templates.find(nm);   // keep `it != end` semantics
                if (it == templates.end()) {
                    // No global by this name — still use the local
                    // as the request's template_decl below. Borrow
                    // `it`'s slot via a temporary by walking the
                    // existing branch with the local node.
                    queue.push_back(Request{lit->second, &n, nullptr, depth});
                    for (const auto& c : n.children) {
                        scan_for_requests(*c, templates, depth, queue, st,
                                           alias_templates,
                                           expanded_storage,
                                           alias_depth, local_templates);
                    }
                    return;
                }
                // Both global and local exist: shadow with the local
                // for the request's template_decl, but follow the
                // global's existing dependency-check semantics.
                const bool cached_dep = has_dependent(*n.children[1]);
                const bool ok = !cached_dep
                                  || args_are_concrete(*n.children[1]);
                if (ok) {
                    queue.push_back(Request{lit->second, &n, nullptr, depth});
                }
                for (const auto& c : n.children) {
                    scan_for_requests(*c, templates, depth, queue, st,
                                       alias_templates, expanded_storage,
                                       alias_depth, local_templates);
                }
                return;
            }
        }
        it = templates.find(nm);
        // #1496 — `templates` is keyed by the BARE name, and an ALIAS
        // template may share it with the class template it names:
        // std/string's `pmr::basic_string<C, T>` is `std::basic_string<
        // C, T, polymorphic_allocator<C>>`. When the resolver pinned
        // the head to the alias template, this TemplateId is NOT a
        // request for the same-named class: queueing it that way
        // filed `basic_string<char, char_traits<char>, allocator<char>>`
        // for `pmr::string` (the WRONG allocator), and `build_mapping`
        // appended the CLASS's defaults to the alias-template-id IN
        // PLACE, so `pmr::basic_string<char>` read two arguments ever
        // after and no alias reduction could bind it again (std/regex's
        // `pmr::smatch` then keyed a `match_results<basic_string<…>::
        // const_iterator, …>` decoy). The pin decides, exactly as the
        // #1176 / #1347 / #1493 pins below do for class templates: the
        // alias-template arm expands it.
        // The head of `H<int>::ptr<int>` carries no pin while `H<int>` is no
        // instance, and that of the member of the instance afterwards; the
        // class template it names declares the member.
        NodePtr unpinned;
        if (n.children[0]->kind == NodeKind::QualifiedName && template_id_names_alias_template(n)) {
            unpinned = deep_copy(n);
            Node& head = *unpinned->children[0];
            head.resolved_decl = head.children.back()->resolved_decl = nullptr;
        }
        const Node& member_id = unpinned ? *unpinned : n;
        if (member_alias_template_of_class_template(member_id, st)) {
            const bool concrete = args_are_concrete(n);
            if (NodePtr named = concrete ? expand_member_alias_template(member_id, st) : nullptr;
                named && expanded_storage && alias_depth < 32) {
                const Node* expanded = named.get();
                expanded_storage->push_back(std::move(named));
                scan_for_requests(*expanded, templates, depth, queue, st, alias_templates,
                                   expanded_storage, alias_depth + 1, local_templates);
            }
            for (const auto& c : n.children) {
                scan_for_requests(*c, templates, depth, queue, st, alias_templates,
                                   expanded_storage, alias_depth, local_templates);
            }
            return;
        }
        const bool head_pins_alias_template = template_id_names_alias_template(n);
        // `W<1>::type::push<int>`: `push` is not the alias template of that name in any class.
        if (it == templates.end() && !head_pins_alias_template && owner_of_member_template_not_made(n, st)) {
            g_scan_waits_for_locals = true;
            for (const auto& c : n.children) {
                scan_for_requests(*c, templates, depth, queue, st, alias_templates,
                                   expanded_storage, alias_depth, local_templates);
            }
            return;
        }
        // `typename Q::template in<int>` in the template with the parameter `Q`: whichever class has an `in`, the
        // argument decides. (The request would write the default arguments of one of them into the name.)
        const Node* const first = n.children[0]->kind == NodeKind::QualifiedName && !n.children[0]->children.empty()
            ? n.children[0]->children[0].get() : nullptr;
        const bool in_a_parameter = first && first->kind == NodeKind::NameRef && first->is_dependent
            && (!first->resolved_decl || first->resolved_decl->kind == DeclKind::TemplateParam);
        if (it != templates.end() && !head_pins_alias_template && !in_a_parameter) {
            // Two-track dependency check. The cached `is_dependent`
            // flag fast-paths the common case where the template id
            // sits at template-definition scope (its args carry
            // template-param NameRefs the resolver flagged
            // `is_dependent=true`). When the cached flag claims
            // dependency, fall back to the live `args_are_concrete`
            // check: `substitute` inherits the flag verbatim from
            // the dependent primary source, so a fully-substituted
            // TemplateId would otherwise never enqueue its inner
            // instantiation request. With the live fallback,
            // instances reachable only through nested type-alias
            // chains (e.g. `allocator_traits<…>::size_type` →
            // `__detail::alloc_size_type<allocator<int>>::type`)
            // materialise alongside the outer instance.
            const bool cached_dep = has_dependent(*n.children[1]);
            // `C<t>` in `template <class T> int f(T t)` is one of each instance.
            // `C<decltype(l)>` with `auto l = T(1);`: the names in the body of a new instance are
            // still those of the pattern.
            const bool waits = depth > 1 && names_local_variable(*n.children[1])
                && !args_are_concrete(*n.children[1]);
            if (waits) g_scan_waits_for_locals = true;
            const bool ok = !waits && (!cached_dep || args_are_concrete(*n.children[1]))
                && !(depth == 1 && names_variable_of_dependent_type(*n.children[1]));
            if (ok) {
                // CB-214 step 3: extract outer use site when the
                // TID is qualified by another TID (`Outer<int,
                // Lam>::Inner<false>` parses as
                // `TID(QN(TID, NameRef Inner), <false>)`).
                const Node* outer_use_site = nullptr;
                Node* owner_path = nullptr;
                if (n.children.size() >= 1 && n.children[0]
                    && n.children[0]->kind == NodeKind::QualifiedName
                    && !n.children[0]->children.empty()
                    && n.children[0]->children[0]) {
                    const Declaration* const pin = class_template_primary(*n.children[0]);
                    NodePtr path;
                    if (n.children[0]->children[0]->kind == NodeKind::TemplateId) {
                        outer_use_site = n.children[0]->children[0].get();
                        if (expanded_storage && n.children[0]->children.size() > 2) path = deep_copy(*n.children[0]);
                    } else if (expanded_storage && (!pin || class_scope_around(pin->owning_scope))) {
                        // `OI::Inner<false>` over `using OI = Outer<int, Lam>;`.
                        path = path_behind_alias(*n.children[0], st);
                    }
                    if (path && path->children[0]->kind == NodeKind::TemplateId) {
                        if (!name_the_owner(*path, st)) owner_path = path.get();
                        outer_use_site = path->children[0].get();
                        expanded_storage->push_back(std::move(path));
                    }
                }
                // #357: `templates` is keyed by the bare name, so a
                // qualified `B::X<int>` would instantiate whichever
                // same-named template was collected first. When the
                // name really is ambiguous, follow the qualifier.
                const Node* picked = pick_namespaced_template(*n.children[0],
                                                               nm);
                const Node* chosen = picked ? picked : it->second;
                // #1176 — a CLASS-scope owner is invisible to the
                // namespace picker above; the head's own pin decides.
                if (const Node* owned = pinned_class_template(n, nm)) {
                    chosen = owned;
                }
                // `S` of `Q<char>::S<int>`, by the body of `Q` that the
                // arguments select: another class may have an `S` as well.
                if (const Node* own = member_template_of(*n.children[0], templates, nullptr, st))
                    chosen = own;
                // #1347 — the same rule one scope out: a TU-LOCAL
                // (unnamed-namespace) class template is invisible to
                // both the namespace picker and the class-owner pin.
                if (const Node* tu_own = pinned_tu_local_template(n, nm)) {
                    chosen = tu_own;
                }
                // #1493 part 3 — a NAMESPACE-scope twin the #357 index
                // cannot see (a body-less primary): the head's pin decides.
                if (const Node* ns_own =
                        pinned_namespace_template(n, nm, chosen, st)) {
                    chosen = ns_own;
                }
                // #742: `templates` holds ONE declaration per bare
                // name, so for an overloaded FUNCTION template this
                // scanner always instantiated the arm collected
                // first — even after the picker had already pinned
                // the use site to another arm (`pick<30>()` →
                // `pick@4:27`, the `N >= 10` overload). Every arm
                // shares the instance key `pick<30>`, so the wrong
                // body shadowed the right one and the SFINAE verdict
                // was silently undone one phase later. When the use
                // site carries a pin to a DIFFERENT function template
                // of the same name, follow the pin.
                bool pinned_arm = false;
                // `b::f<int>`: the overloads that `b` declares, by one of them. (The path has no
                // declaration while several are possible.)
                if (const Node& path = *n.children[0]; path.kind == NodeKind::QualifiedName) {
                    const auto of_function = [&](const Declaration* d) {
                        const Node* const declared = d && d->is_template ? d->template_decl_node.get() : nullptr;
                        const Node* const f = declared ? template_wrapped_decl(*declared) : nullptr;
                        if (!f || (f->kind != NodeKind::FuncDef && f->kind != NodeKind::FuncDecl)
                            || template_decl_name(*f) != nm) return false;
                        chosen = declared;
                        return true;
                    };
                    const Declaration* const first = path.children.empty() ? nullptr : path.children[0]->resolved_decl;
                    if (!of_function(path.resolved_decl) && first && first->owning_scope) {
                        LookupRequest req;
                        for (const NodePtr& c : path.children) {
                            if (c->kind == NodeKind::NameRef)
                                req.path.push_back(req.path.empty() ? std::string_view(first->name) : c->text);
                        }
                        req.from_scope = first->owning_scope;
                        if (req.path.size() == path.children.size()) {
                            const LookupResult found = lookup(st, req);
                            std::any_of(found.candidates.begin(), found.candidates.end(), of_function);
                        }
                    }
                }
                if (const Node* pinned = pinned_function_template(n)) {
                    if (template_decl_name(
                            *template_wrapped_decl(*pinned)) == nm) {
                        chosen = pinned;
                        pinned_arm = true;
                    }
                }
                // Not pinned yet (the scanner runs before the first
                // resolve pass) and the name has several function-
                // template arms: take the first arm whose signature
                // SURVIVES substitution of the explicit arguments —
                // the same [temp.deduct]/8 probe the picker applies —
                // instead of blindly the first collected. Everything
                // the probe cannot introspect keeps today's order.
                bool arm_undecided = false;   // its signature names a member of a class not made yet
                // No call has a function of a template whose constraints refuse the written arguments.
                const auto constraints_refuse = [&](const Node& arm) {
                    const Declaration* const d = st.primary_for_template_decl(&arm);
                    if (!d || d->kind != DeclKind::Function) return false;
                    const semantics::NotingNoAtoms only_what_is_known;   // `to<C>(r)` in a template names its parameter
                    return template_constraints_fail(*d, *n.children[1], st, d->owning_scope);
                };
                if (!pinned_arm) {
                    auto oit = g_fn_overloads.find(nm);
                    // The index is by BARE name, so `operator()` holds
                    // every class's call operator: only arms declared
                    // in the same scope as the collected one are its
                    // overloads.
                    const Scope* home = st.scope_for(chosen);
                    const Scope* home_parent = home ? home->parent : nullptr;
                    // #3163 — and whose explicit arguments FIT its
                    // parameters by kind, by the picker's own predicate
                    // (`explicit_template_arg_fit`), so no instance is
                    // filed for an arm the picker rejects (`m<int>` from
                    // `template<int N> int m()`, which then shared the
                    // key `m<int>` with the `template<class T>` arm the
                    // call is pinned to). The scanner does not know the
                    // use site's scope, so a class template's name is
                    // first read as NO type — the template template arm
                    // is its exact fit, and where a type arm could take
                    // the injected-class-name too the call is ambiguous
                    // ([temp.local]/1) — and only when no arm fits that
                    // way, as possibly the injected-class-name.
                    const auto explicit_args_fit = [&](const Node& arm,
                                                       InjectedName inj) {
                        const Node* params = arm.children.empty()
                            ? nullptr : arm.children[0].get();
                        if (!params
                            || params->kind != NodeKind::TemplateParamList) {
                            return true;
                        }
                        std::size_t pi = 0;
                        for (const auto& a : n.children[1]->children) {
                            if (!a) continue;
                            // No fixed position past an expansion; the
                            // arity is `build_mapping`'s question.
                            if (a->kind == NodeKind::PackExpansion
                                || pi >= params->children.size()) {
                                return true;
                            }
                            const Node* tp = params->children[pi].get();
                            if (tp && explicit_template_arg_fit(
                                          *tp, *a, inj, st.target_info())
                                          == ExplicitArgFit::Misfits) {
                                return false;
                            }
                            if (!tp || !tp->is_pack) ++pi;
                        }
                        return true;
                    };
                    if (oit != g_fn_overloads.end() && oit->second.size() >= 2
                        && args_are_concrete(*n.children[1])) {
                        bool arm_found = false;
                        for (int pass = 0; pass < 2 && !arm_found; ++pass)
                        for (const Node* arm : oit->second) {
                            const Scope* as = st.scope_for(arm);
                            if (!as || !home_parent || as->parent != home_parent) {
                                continue;
                            }
                            if (!explicit_args_fit(*arm, pass == 0
                                                       ? InjectedName::No
                                                       : InjectedName::Maybe)) {
                                continue;
                            }
                            // `std::get<1>(p)`: the types of a `variant` are deduced by the call, so the signature
                            // is not that of `variant<>`. No request is made for such an arm (#992, below).
                            if (fn_template_pack_left_to_deduction(*arm, n)) {
                                chosen = arm;
                                arm_found = true;
                                break;
                            }
                            SubstitutionMap m;
                            SubstitutionPackMap pm;
                            NodePtr probe = deep_copy(n);
                            DefaultFillScratch scratch{probe.get()};
                            if (!build_mapping(*arm, *probe, m, pm, st)) continue;
                            const Scope* sc = st.scope_for(arm);
                            if (!sc) sc = &st.root();
                            const long waited_before = class_requests_waited_for();
                            if (constraints_refuse(*arm)
                                || function_template_signature_prunes(*arm, m, pm,
                                                                   st, sc)
                                || used_template_default_prunes(*arm, m, pm,
                                    st, sc, probe->children[1].get())) {
                                continue;
                            }
                            chosen = arm;
                            arm_found = true;
                            arm_undecided = class_requests_waited_for() != waited_before;
                            break;
                        }
                    }
                }
                // #1786 — whichever arm was chosen, a forward
                // declaration is materialised from its definition.
                chosen = function_template_definition(chosen, st);
                // Explicit template-ids are scanned before overload
                // resolution. They must obey the same default-argument
                // SFINAE gate as deduced calls, even for one overload.
                const Node* chosen_body = template_wrapped_decl(*chosen);
                if (chosen_body && (chosen_body->kind == NodeKind::FuncDef
                                    || chosen_body->kind == NodeKind::FuncDecl)) {
                    SubstitutionMap m;
                    SubstitutionPackMap pm;
                    NodePtr probe = deep_copy(n);
                    DefaultFillScratch scratch{probe.get()};
                    if (build_mapping(*chosen, *probe, m, pm, st)) {
                        const Scope* sc = st.scope_for(chosen);
                        if (!sc) sc = &st.root();
                        if (constraints_refuse(*chosen)
                            || used_template_default_prunes(*chosen, m, pm, st,
                                                         sc, probe->children[1].get())) {
                            return;
                        }
                    }
                }
                // #992 — REFUSE a partial key. A function template
                // whose pack the call deduces is never completely
                // keyed by the explicit list; queueing it here files a
                // dead instance whose body substituted the pack with
                // nothing. The call site's own deduction (the C3
                // picker through `instantiate_on_demand`) files the
                // complete key. So does it for an arm that is not decided yet.
                if (arm_undecided || fn_template_pack_left_to_deduction(*chosen, n)) {
                    if (std::getenv("CPPLET_DBG_CHAIN")) {
                        std::fprintf(stderr,
                                      "[DBG-CHAIN] scan_for_requests reject"
                                      " incomplete-explicit-args %.*s\n",
                                      static_cast<int>(nm.size()), nm.data());
                    }
                } else {
                    queue.push_back(Request{chosen, &n,
                                             nullptr, depth, outer_use_site});
                    queue.back().owner_path = owner_path;
                }
            }
        } else if (alias_templates) {
            // Alias-template expansion. `bool_constant<false>` is
            // `using bool_constant = integral_constant<bool, B>;` —
            // not in `templates` (which only holds class / func
            // templates). Substitute the alias body with the
            // TemplateId's args bound to the alias's params and
            // re-scan the result so the underlying class instance
            // (`integral_constant<bool, false>`) lands in the
            // queue. Restricted to bodies whose top-level shape is a
            // bare class TemplateId — bodies shaped like
            // `typename X<T>::type` (QualifiedName-headed) are
            // skipped to avoid materialising identity-stub member
            // chains that would reintroduce ref/cv types into
            // pair / make_pair / decay paths. For non-class alias
            // chains that terminate at a builtin scalar (e.g.
            // `using ct_t<T,U> = typename ct<T,U>::type;`,
            // `ct_t<int,int>(m)`), the functional-cast branch in
            // `lower_call_expr` chases the alias via `lower_type`
            // instead. CB-29.
            auto ait = alias_templates->find(nm);
            // #1496 — a head pinned to an alias template names THAT
            // alias template, whatever the bare-name index collected.
            const Node* pinned_alias_tdecl = nullptr;
            if (head_pins_alias_template) {
                const Node& h = *n.children[0];
                const Declaration* d = h.resolved_decl;
                if (!d && h.kind == NodeKind::QualifiedName
                    && !h.children.empty() && h.children.back()) {
                    d = h.children.back()->resolved_decl;
                }
                if (d) pinned_alias_tdecl = d->template_decl_node;
            }
            if ((pinned_alias_tdecl || ait != alias_templates->end())
                && !has_dependent(*n.children[1])) {
                const Node& tdecl =
                    pinned_alias_tdecl ? *pinned_alias_tdecl : *ait->second;
                if (tdecl.children.size() >= 2) {
                    const Node* wrapped =
                        template_wrapped_decl(tdecl);
                    // #2141 — the alias's TYPE is what the use site
                    // names, and a `decltype` operand in it is how that
                    // type is computed: `bp<T, U> = decltype(dv<pr<U>>()
                    // .F(dv<T>()))` names `pr<double>` for `bp<double,
                    // double>`, whose members the operand's call needs
                    // complete ([temp.inst]/2–3). A bare-TemplateId body
                    // is scanned whole (CB-29 above); any other body
                    // shape keeps CB-29's skip for its type structure
                    // and scans only its `decltype` operands — the same
                    // request rule every TemplateId in an instance body
                    // gets.
                    const Node* body_node =
                        (wrapped
                         && wrapped->kind == NodeKind::UsingAliasDecl
                         && wrapped->children.size() >= 2)
                            ? wrapped->children[1].get() : nullptr;
                    const bool whole_body =
                        body_node && body_node->kind == NodeKind::TemplateId;
                    // Only for arguments that name no type alias
                    // (`names_type_alias` above).
                    const bool decltype_operands =
                        body_node && !whole_body
                        && subtree_has_decltype(*body_node)
                        && !names_type_alias(*n.children[1]);
                    // A body naming a MEMBER of a class template
                    // specialisation, `typename nth<I, Ts...>::type`,
                    // names that member of the instance, so the class
                    // itself is needed complete ([temp.inst]/2) wherever
                    // the alias is used — a block-scope `using J =
                    // second_t<Ts...>;` in a function template body is
                    // reached by no other request, and the type did not
                    // lower ("sizeof: type unresolved") unless the same
                    // instance was requested elsewhere. Only the
                    // qualifying class template-id is scanned, never the
                    // member chain behind it (CB-29 above), and only when
                    // that member is itself declared as another
                    // specialisation or its member (`member_type_is_chained`):
                    // a member written as a plain type
                    // (`remove_cv_t<const int>`) lowers from the pick
                    // alone, and requesting every class a trait alias
                    // names cost a whole extra resolve round on a
                    // std/string compile.
                    const Node* member_qualifier =
                        (body_node && !whole_body && !decltype_operands
                         && body_node->kind == NodeKind::QualifiedName
                         && body_node->children.size() == 2
                         && body_node->children[0]
                         && body_node->children[0]->kind
                                == NodeKind::TemplateId
                         && !template_id_names_alias_template(
                                *body_node->children[0])
                         && member_type_is_chained(
                                *body_node->children[0],
                                *body_node->children[1], st))
                            ? body_node->children[0].get() : nullptr;
                    // `typename K<sizeof(Hold<T>) == 16>::t`: not requested
                    // either, but its value is computed here, where the
                    // classes it asks about can still be made.
                    const Node* valued_qualifier =
                        (body_node && !whole_body && !decltype_operands && !member_qualifier
                         && qualifier_computes_a_value(*body_node))
                            ? body_node->children[0].get() : nullptr;
                    // `using L = trait_t<int>; L x;` over `trait<T>::type = Box<T>`: the class it
                    // names may be named nowhere else. One among the arguments is requested as such.
                    if (body_node && !whole_body && !decltype_operands && expanded_storage
                        && body_node->kind == NodeKind::QualifiedName && args_are_concrete(*n.children[1])) {
                        NodePtr named = try_reduce_alias_template_id_decided(n, st);
                        const Node* cls = named.get();
                        while (cls && !cls->children.empty()
                               && (cls->kind == NodeKind::QualifiedType || cls->kind == NodeKind::ReferenceType
                                   || cls->kind == NodeKind::PointerType || cls->kind == NodeKind::ArrayType))
                            cls = cls->children[0].get();
                        if (cls && cls->kind == NodeKind::TemplateId && args_are_concrete(*cls)
                            && !contains_subterm(*n.children[1], *cls)) {
                            expanded_storage->push_back(std::move(named));
                            scan_for_requests(*cls, templates, depth, queue, st, alias_templates, expanded_storage,
                                              alias_depth + 1, local_templates, surrounding_template_names);
                        }
                    }
                    if (whole_body || decltype_operands || member_qualifier || valued_qualifier) {
                        const Node& body = member_qualifier ? *member_qualifier
                            : valued_qualifier ? *valued_qualifier : *body_node;
                        SubstitutionMap mapping;
                        SubstitutionPackMap pack_map;
                        // `H::s<char>` with `template <class U, class W = T> using s`: the
                        // `T` of the class that `H` is, no argument to keep in the tree.
                        const NodePtr probe = n.children[0]->kind == NodeKind::QualifiedName ? deep_copy(n) : nullptr;
                        DefaultFillScratch scratch{probe.get()};
                        if (build_mapping(tdecl, probe ? *probe : n, mapping, pack_map, st)) {
                            SubstitutionResult sub =
                                substitute(body, mapping, pack_map, st.target_info());
                            if (sub.ok && sub.tree && expanded_storage) {
                                // #2171 (N1) — the request is keyed by
                                // the VALUES the pick chooses by.
                                if (whole_body || member_qualifier || valued_qualifier) {
                                    fold_intrinsic_template_args(*sub.tree, st);
                                    semantics::evaluate_nttp_args_for_key_in(
                                        *sub.tree, st);
                                }
                                const Node* expanded = sub.tree.get();
                                expanded_storage->push_back(std::move(sub.tree));
                                std::vector<const Node*> roots;
                                if (valued_qualifier) {
                                    // `K<O<T>::In::value>::t`: the value is
                                    // read from the instance of `O<T>`.
                                    if (!nttp_args_are_values(*expanded))
                                        collect_member_class_owners(*expanded, roots);
                                } else if (member_qualifier
                                           && !nttp_args_are_values(*expanded)) {
                                    // keyed by no value: no request
                                } else if (whole_body || member_qualifier) {
                                    roots.push_back(expanded);
                                } else {
                                    collect_decltype_operands(*expanded,
                                                              roots);
                                }
                                for (const Node* r : roots) {
                                    scan_for_requests(*r, templates,
                                                       depth, queue, st,
                                                       alias_templates,
                                                       expanded_storage,
                                                       alias_depth + 1,
                                                       local_templates,
                                                       surrounding_template_names);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // CB-206 — when descending into a TemplateDecl with dependent
    // params, build a set of templates DECLARED INSIDE its body
    // and pass that as the surrounding-template name set for the
    // recursion. Inner TemplateId references whose name is in this
    // set are skipped at root-scan queueing (see the
    // `is_surrounded` check above); references to external
    // templates pass through normally so primary-body shapes like
    // `: integral_constant<size_t, 0>` (which names a NAMESPACE-
    // scope template) still queue. Explicit specializations
    // (`template<> struct foo<int> { … }`) have an empty
    // TemplateParamList and don't introduce dependent params, so
    // their body is treated as fully concrete and no
    // surrounding-name shadowing applies.
    auto has_dependent_params = [](const Node& tdecl) {
        if (tdecl.children.empty() || !tdecl.children[0]) return false;
        const Node& params = *tdecl.children[0];
        if (params.kind != NodeKind::TemplateParamList) return false;
        for (const auto& p : params.children) {
            if (!p) continue;
            if (p->kind == NodeKind::TemplateTypeParam
                || p->kind == NodeKind::TemplateNonTypeParam
                || p->kind == NodeKind::TemplateTemplateParam) {
                return true;
            }
        }
        return false;
    };
    std::unordered_set<std::string_view> child_surrounding_storage;
    const std::unordered_set<std::string_view>* child_surrounding =
        surrounding_template_names;
    if (n.kind == NodeKind::TemplateDecl && has_dependent_params(n)) {
        if (surrounding_template_names) {
            child_surrounding_storage = *surrounding_template_names;
        }
        std::unordered_map<std::string_view, const Node*> inner;
        collect_templates(n, inner);
        for (auto& kv : inner) {
            child_surrounding_storage.insert(kv.first);
        }
        child_surrounding = &child_surrounding_storage;
    }
    // CB-214 step 3: QualifiedName(OuterTID, InnerTID) — the nested
    // class template `Inner` reached through `Outer<int, Lam>::
    // Inner<false>`. The standard child walk queues both TIDs
    // without context; we additionally walk the chain in pairs
    // and, on the most recent pair-queue, look up Inner's
    // request and stamp it with `outer_use_site = OuterTID` so
    // the queue loop can find the materialised outer instance
    // and propagate its args into the inner mapping.
    // `struct S<int> : Base<char>` is made after `Base<char>`: a closure in it reads the
    // members of the base when it is made.
    const bool specialization = n.kind == NodeKind::ClassDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::TemplateId;
    const std::size_t waits = semantics::waiting_arm(n);
    for (std::size_t k = 0; k < n.children.size(); ++k) {
        const std::size_t i = specialization ? (k + 1) % n.children.size() : k;
        if (i != 0 && i == waits) continue;
        const Node* c = n.children[i].get();
        // `friend It<!C>;` makes no class.
        if (c->kind == NodeKind::TemplateId && i > 0 && n.children[i - 1] && n.children[i - 1]->kind == NodeKind::TokenKw
            && n.children[i - 1]->keyword_id == KeywordId::Friend) continue;
        if (const Node* own = member_template_at(n, i, templates, local_templates, st)) {
            fill_defaults_in_path(n, i, *own, st);
            c = c->children[1].get();
        }
        scan_for_requests(*c, templates, depth, queue, st,
                           alias_templates, expanded_storage,
                           alias_depth, local_templates,
                           child_surrounding);
    }
}

}  // namespace instantiate_internal

// #2141 — see instantiate.h.
void request_decltype_operand_classes(const Node& tree, SymbolTable& st) {
    std::vector<const Node*> roots;
    collect_decltype_operands(tree, roots);
    std::function<void(const Node&)> walk = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
            && n.children[0] && n.children[1]
            && n.children[1]->kind == NodeKind::TemplateArgList
            && args_are_concrete(*n.children[1])) {
            const Node& head = *n.children[0];
            const Declaration* hd = head.resolved_decl;
            if (!hd && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                hd = head.children.back()->resolved_decl;
            }
            const Node* td = hd ? hd->template_decl_node.get() : nullptr;
            const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
            if (td && td->kind == NodeKind::TemplateDecl && wrapped
                && wrapped->kind == NodeKind::ClassDecl) {
                SubstitutionMap mapping;
                SubstitutionPackMap pack_mapping;
                complete_default_arguments(*n.children[1], st);
                if (build_mapping(*td, n, mapping, pack_mapping, st)) {
                    defer_object_call_request(st, *td, mapping,
                                              pack_mapping, nullptr);
                }
            }
        }
        for (const auto& c : n.children) {
            if (c) walk(*c);
        }
    };
    for (const Node* r : roots) walk(*r);
}

namespace instantiate_internal {
namespace {

// #2845 — see instantiate.h.
// The alias TEMPLATE a template-id's head names, when its pattern
// computes the type through a `decltype` (null otherwise).
const Node* decltype_alias_template_of(const Node& n, const Node** pattern) {
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *n.children[0];
    const Declaration* hd = head.resolved_decl;
    if (!hd && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        hd = head.children.back()->resolved_decl;
    }
    const Node* td = hd ? hd->template_decl_node.get() : nullptr;
    const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
    if (!td || td->kind != NodeKind::TemplateDecl || !wrapped
        || wrapped->kind != NodeKind::UsingAliasDecl
        || wrapped->children.size() < 2 || !wrapped->children[1]
        || !subtree_has_decltype(*wrapped->children[1])) {
        return nullptr;
    }
    if (pattern) *pattern = wrapped->children[1].get();
    return td;
}

// The class template-id a type names once references, cv and (for `->`)
// one pointer level are peeled; null otherwise.
const Node* class_tid_of_type(const Node* t, bool peel_pointer) {
    while (t) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
        } else if (peel_pointer && t->kind == NodeKind::PointerType) {
            peel_pointer = false;
            t = t->children.empty() ? nullptr : t->children[0].get();
        } else {
            break;
        }
    }
    return (t && t->kind == NodeKind::TemplateId) ? t : nullptr;
}

}  // namespace
}  // namespace instantiate_internal

bool constraint_reaches_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (decltype_alias_template_of(n, nullptr)) return true;
    for (const auto& c : n.children) {
        if (c && constraint_reaches_decltype(*c)) return true;
    }
    return false;
}

namespace instantiate_internal {
namespace {

thread_local long g_class_requests_waited_for = 0;
thread_local long g_nameless_requests = 0;

}  // namespace
}  // namespace instantiate_internal

long class_requests_waited_for() { return g_class_requests_waited_for; }
void note_class_request_waited_for() { ++g_class_requests_waited_for; }

long nameless_requests() { return g_nameless_requests; }
bool note_nameless_request() { ++g_nameless_requests; return false; }

bool explicit_member_class_of(SymbolTable& st, const Declaration* primary, const Node& head,
                              std::string_view name, const Node*& spec) {
    spec = nullptr;
    if (!nested_class_member_specialized(st, primary, name, /*in_plain_class=*/!primary))
        return true;
    if (!primary || head.kind != NodeKind::TemplateId || head.children.size() < 2
        || !head.children[1]) return false;
    std::vector<const Node*> args;
    for (const auto& a : head.children[1]->children) args.push_back(a.get());
    return explicit_member_class_spec_for(st, *primary, head, args, name, spec);
}

NodePtr complete_member_template_id(const Node& tid, SymbolTable& st, const Declaration** named) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0] || !tid.children[1]
        || tid.children[0]->kind != NodeKind::QualifiedName || tid.children[0]->children.size() < 2) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* own = type_of_instance(head, st);
    if (!own) {   // `H::In`, a member of a class that is no template
        const Node* const before = head.children[head.children.size() - 2].get();
        const Declaration* const cls = before && before->kind == NodeKind::NameRef ? before->resolved_decl : nullptr;
        const Scope* const scope = cls && cls->kind == DeclKind::Type && !cls->is_template ? cls->introduced_scope : nullptr;
        const auto* const members = scope_pred::is_class(scope) && head.children.back()
            ? scope->find_direct(head.children.back()->text) : nullptr;
        if (members && members->size() == 1) own = members->front();
        else if (members && head.resolved_decl && std::find(members->begin(), members->end(), head.resolved_decl) != members->end())
            own = head.resolved_decl;
    }
    if (!own || !own->is_template || !own->template_decl_node || !own->ast_node
        || own->ast_node->kind != NodeKind::ClassDecl) return nullptr;
    NodePtr id = deep_copy(tid);
    DefaultFillScratch scratch{id.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(*own->template_decl_node, *id, mapping, packs, st)) return nullptr;
    *named = own;
    return id;
}

// The instance that `Outer<short>::Box`, or `O2::Box` with `using O2 = Outer<short>;`, names a member template of.
static const Declaration* instance_before_the_last_name(const Node& head, SymbolTable& st) {
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) return nullptr;
    const NodePtr path = deep_copy(head);
    path->children.pop_back();
    path->resolved_decl = nullptr;
    const Node& owner = path->children.size() == 1 ? *path->children[0] : *path;
    const Declaration* const cls = class_decl_for_type(owner, st, nullptr, st.instance_registry());
    return cls && cls->is_specialization && !cls->is_dependent ? cls : nullptr;
}

bool request_class_instance(const Node& tid, SymbolTable& st) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (!registry || tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList
        || !args_are_concrete(*tid.children[1])) {
        return false;
    }
    // `el<1, val<R>>` while `val<R>` stands for no type yet: the class for that name would be the primary template.
    if (pattern_holds_alias_template(*tid.children[1])) {
        NodePtr read = deep_copy(*tid.children[1]);
        reduce_inferred_alias_ids(read, st);
        if (!read || pattern_holds_alias_template(*read)) return false;
    }
    const Node& head = *tid.children[0];
    const Declaration* hd = head.resolved_decl;
    if (!hd && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        hd = head.children.back()->resolved_decl;
        // `G<int>::Pre<U>`, once `G<int>` is made: which specialization of `Pre` it is, the text of `G` does not say.
        if (!hd && holds_template_id(head)) hd = qualified_member_type_decl(head, st, nullptr);
        if (hd && !head.children.back()->resolved_decl && st.specializations_of(hd).empty()) hd = nullptr;
    }
    const Node* td = hd ? hd->template_decl_node.get() : nullptr;
    const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
    if (!td || td->kind != NodeKind::TemplateDecl || !wrapped
        || wrapped->kind != NodeKind::ClassDecl) {
        return false;
    }
    // build_mapping fills defaults in place. The arguments may be as the program writes them:
    // `pair<unique_ptr<V>, int>` is `pair<unique_ptr<V, default_delete<V>>, int>` and has no instance of its own.
    const NodePtr filled = deep_copy(tid);
    complete_default_arguments(*filled, st);
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    // A member template of a class template has one set of instances for each instance of that.
    const Declaration* const outer = request_needs_outer_instance(*td, st) ? instance_before_the_last_name(head, st) : nullptr;
    if (!build_mapping(*td, *filled, mapping, packs, st)
        || mapping_binds_unresolved_name(mapping, packs)) return false;   // `materialize_one` would refuse it
    if (mapping_names_local_alias_without_type(mapping, packs, st)) {
        ++g_class_requests_waited_for;
        return true;
    }
    if (find_existing_instance(*td, mapping, packs, outer, st, *registry)
        || !defer_object_call_request(st, *td, mapping, packs, outer)) {
        return false;
    }
    ++g_class_requests_waited_for;
    return true;
}

bool names_member_of_base_to_be_made(const Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::QualifiedName && n.children.size() >= 2 && n.children.back() && !n.children.back()->resolved_decl) {
        const Node* const owner = n.children[n.children.size() - 2].get();
        const Declaration* const cls = owner ? owner->resolved_decl : nullptr;
        bool unknown = false;
        if (cls && cls->kind == DeclKind::Type && !cls->is_template
            && (uninstantiated_base_member(st, cls, n.children.back()->text, &unknown) || unknown)) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_member_of_base_to_be_made(*c, st); });
}

void request_measured_classes(const Node& n, SymbolTable& st) {
    if ((n.kind == NodeKind::SizeofType || n.kind == NodeKind::SizeofExpr) && !n.children.empty() && n.children[0])
        (void)request_class_instance(*n.children[0], st);
    for (const NodePtr& c : n.children) if (c) request_measured_classes(*c, st);
}

bool request_qualifying_classes(const Node& n, SymbolTable& st) {
    bool waiting = false;
    if (n.kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
            const Node* q = n.children[i].get();
            // `PT::rebind<char>` with `using PT = Traits<P>;`.
            for (int hop = 0; q && q->kind == NodeKind::NameRef && hop < 8; ++hop) {
                const Declaration* const d = q->resolved_decl;
                q = d && !d->is_template && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            }
            if (q && q->kind == NodeKind::TemplateId && !class_instance_for_layout(*q, st))
                waiting |= request_class_instance(*q, st);
        }
    }
    for (const auto& c : n.children)
        if (c) waiting |= request_qualifying_classes(*c, st);
    return waiting;
}

bool request_constraint_decltype_classes(const Node& tree, SymbolTable& st,
                                         const Scope* scope) {
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry) return false;
    bool pending = false;
    std::vector<NodePtr> owned;   // alias expansions and inferred types
    constexpr int kMaxAliasDepth = 8;
    // A class whose COMPLETENESS the operand needs: request its instance.
    auto need = [&](const Node& tid) {
        if (request_class_instance(tid, st)) pending = true;
    };
    auto need_type_of = [&](const Node& expr, const Scope* sc, bool peel_ptr) {
        UnevaluatedOperandScope unevaluated(sc);
        NodePtr ty = infer_type(expr, st, sc, registry);
        if (!ty) return;
        owned.push_back(std::move(ty));
        if (const Node* tid = class_tid_of_type(owned.back().get(), peel_ptr)) {
            need(*tid);
        }
    };
    std::function<void(const Node&, bool, int, const Scope*)> walk =
        [&](const Node& n, bool in_decltype, int alias_depth, const Scope* sc) {
        if (n.kind == NodeKind::DecltypeExpr) in_decltype = true;
        const Node* pattern = nullptr;
        if (alias_depth < kMaxAliasDepth && n.children.size() >= 2
            && n.children[1] && args_are_concrete(*n.children[1])) {
            if (const Node* td = decltype_alias_template_of(n, &pattern)) {
                // The substituted pattern, walked in the alias's own
                // scope (the arm-A rule of `scan_for_requests`).
                SubstitutionMap mapping;
                SubstitutionPackMap pack_mapping;
                owned.push_back(deep_copy(n));
                if (build_mapping(*td, *owned.back(), mapping, pack_mapping, st)) {
                    SubstitutionResult sub = substitute(*pattern, mapping,
                                                        pack_mapping, st.target_info());
                    if (sub.ok && sub.tree) {
                        const Scope* def = st.scope_for(td);
                        if (!def) def = st.scope_for(template_wrapped_decl(*td));
                        owned.push_back(std::move(sub.tree));
                        walk(*owned.back(), in_decltype, alias_depth + 1,
                             def ? def : sc);
                    }
                }
            }
        }
        if (in_decltype) {
            // [temp.inst]/2–3: only an operand that needs the class
            // COMPLETE instantiates it — a member access on an object of
            // that type, a name qualified by it, `sizeof` of it. A
            // pointer or reference to it, or a mention as a template
            // argument, does not.
            if (n.kind == NodeKind::MemberAccess && !n.children.empty()
                && n.children[0]) {
                need_type_of(*n.children[0], sc,
                             n.punct_id == PunctuatorId::Arrow);
            } else if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
                       && value_category::names_variable_template(*ast_helpers::peel_parens(n.children[0].get()))) {
                need_type_of(*n.children[0], sc, false);
            } else if (n.kind == NodeKind::QualifiedName) {
                for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
                    if (n.children[i]
                        && n.children[i]->kind == NodeKind::TemplateId) {
                        need(*n.children[i]);
                    }
                }
            } else if (n.kind == NodeKind::SizeofType && !n.children.empty()
                       && n.children[0]) {
                if (const Node* tid = class_tid_of_type(n.children[0].get(),
                                                        false)) {
                    need(*tid);
                }
            } else if (n.kind == NodeKind::SizeofExpr && !n.children.empty()
                       && n.children[0]) {
                need_type_of(*n.children[0], sc, false);
            }
        }
        for (const auto& c : n.children) {
            if (c) walk(*c, in_decltype, alias_depth, sc);
        }
    };
    walk(tree, false, 0, scope);
    return pending;
}

static std::unordered_set<std::uint64_t> g_deferred_member_functions;   // by `Node::serial`
bool some_classes_are_deferred() { return g_some_classes_are_deferred; }

void set_member_function_deferred(const Node& function, bool deferred) {
    if (deferred) g_deferred_member_functions.insert(function.serial);
    else g_deferred_member_functions.erase(function.serial);
}
bool member_function_is_deferred(const Node& function) { return g_deferred_member_functions.count(function.serial) != 0; }
