#include "semantics/specialize.h"

#include "semantics/ast_helpers.h"

#include <cstdio>
#include <cstdlib>

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

// The scope holding a class's members (object_class.h). Redeclared
// here rather than included so this file keeps `struct Scope` /
// `struct Declaration` — object_class.h spells both `class` and the
// mismatched tags warn.
const Scope* class_scope_of(const Declaration& cls);

// #1030 — the instantiator's "this template argument was synthesised
// from a parameter DEFAULT" predicate (instantiate.cpp; the live
// pointer-set OR the CB-201(a) node flag). Forward-declared rather
// than included for the same reason as `class_scope_of` above, and
// exactly as canonical_name.cpp declares it.
bool template_arg_is_default_filled(const Node& arg);


namespace {

// A type shape still carrying an undeduced `auto` placeholder.
// `reduce_arg_once` below must refuse one: `auto& y = a;` has a
// DECLARED type of `auto&` until `resolve_auto_types` runs, and that
// pass runs AFTER the variable-template fold which is one of this
// matcher's callers. Deducing `T = auto` from it would pick the `T&`
// spec with a garbage mapping — strictly worse than the current
// fall-through to the primary. Mirrors `instantiate.cpp`'s
// `spells_placeholder`, which guards the registry-key side of the
// same reduction.
// CPPLET_DBG_SFINAE=1 also traces this matcher: one line per
// `select_specialization` (spec count, requested arity), per direct
// pattern miss, and per #735 impossible-member rejection.
const bool g_dbg_spec = std::getenv("CPPLET_DBG_SFINAE") != nullptr;

bool spells_auto_placeholder(const Node& t) {
    if (t.kind == NodeKind::BuiltinType && t.keyword_id == KeywordId::Auto) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && spells_auto_placeholder(*c)) return true;
    }
    return false;
}

// `decltype(id-expression)` → the DECLARED type of the named entity
// ([dcl.type.decltype]/1.1).
//
// Deliberately narrow, and deliberately the SAME operand set that
// `canonical::spell`'s DecltypeExpr leg (canonical_name.cpp) and
// `instantiate.cpp`'s `try_reduce_decltype_arg` fallback already
// accept, so the registry KEY and this matcher reduce identically:
//   * only a bare NameRef operand — a PARENTHESISED operand is typed
//     by value category ([dcl.type.decltype]/1.2), which needs an
//     expression classifier this matcher has no business running;
//   * only a Variable declaration with a declared-type slot.
// Returns a BORROWED pointer into that declaration's own AST, which
// outlives the match (the same lifetime discipline `SubstitutionMap`
// entries already rely on).
const Node* decltype_declared_type(const Node& n) {
    if (n.kind != NodeKind::DecltypeExpr) return nullptr;
    if (n.children.size() != 1 || !n.children[0]) return nullptr;
    const Node& inner = *n.children[0];
    if (inner.kind != NodeKind::NameRef) return nullptr;
    const Declaration* d = inner.resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->ast_node) return nullptr;
    const Node& dn = *d->ast_node;
    if (dn.kind != NodeKind::VarDecl && dn.kind != NodeKind::ParamDecl
        && dn.kind != NodeKind::FieldDecl) {
        return nullptr;
    }
    if (dn.children.empty() || !dn.children[0]) return nullptr;
    if (spells_auto_placeholder(*dn.children[0])) return nullptr;
    return dn.children[0].get();
}

// Collect the spec's own template type-param names (deducible names
// in the spec's pattern). Empty for explicit specs.
std::unordered_set<std::string_view> spec_type_params(
    const Declaration& spec) {
    std::unordered_set<std::string_view> out;
    if (!spec.template_decl_node) return out;
    const Node& td = *spec.template_decl_node;
    if (td.children.empty()) return out;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return out;
    for (const auto& p : params.children) {
        if (!p) continue;
        // Include both type-template-params (`class T`) and non-type
        // template params (`int N`) — `deduce_pattern`'s ArrayType
        // size-slot binding (`T[N]` partial-spec head) needs N in
        // the param set so the NameRef `N` in the pattern gets
        // recognised as deducible. CB-50.
        if (p->kind == NodeKind::TemplateTypeParam) {
            if (p->children.empty()) continue;
            if (p->children[0]->kind != NodeKind::NameRef) continue;
            out.insert(p->children[0]->text);
        } else if (p->kind == NodeKind::TemplateNonTypeParam) {
            // children[0] = type, children[1] = name.
            if (p->children.size() < 2 || !p->children[1]) continue;
            if (p->children[1]->kind != NodeKind::NameRef) continue;
            out.insert(p->children[1]->text);
        }
    }
    return out;
}

// Helper: name (string) of the spec's pack template param, if any.
// Empty when the spec has no pack template parameter.
std::string_view spec_pack_template_name(const Declaration& spec) {
    if (!spec.template_decl_node) return {};
    const Node& td = *spec.template_decl_node;
    if (td.children.empty()) return {};
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return {};
    for (const auto& p : params.children) {
        if (!p->is_pack) continue;
        if (p->kind == NodeKind::TemplateTypeParam
            && !p->children.empty()
            && p->children[0]->kind == NodeKind::NameRef) {
            return p->children[0]->text;
        }
    }
    return {};
}

// Type shapes that can never own a nested member — a `typename
// P::member` written against one of these is ill-formed, never a
// lookup that might still succeed. Class-ish shapes (NameRef,
// QualifiedName, TemplateId, cv-qualified wrappers, …) all stay
// out of this set so the check below only ever fires on a
// certainty.
bool is_definitely_memberless(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::FunctionType:
            return true;
        default:
            return false;
    }
}

// [temp.deduct]/8 — a partial spec whose pattern spells `typename
// P::member` for one of its own deducible params P drops out of the
// candidate set when the deduced binding for P has no such member.
// The canonical shape is the detection idiom:
//
//   template<class I, class = void> struct iterator_traits {};
//   template<class I> struct iterator_traits<I,
//       void_t<typename I::value_type, …>> { … };
//   template<class T> struct iterator_traits<T*> { … };
//
// For `iterator_traits<int*>` the middle spec must die on
// `typename int*::value_type`, leaving the pointer spec. cpplet's
// matcher otherwise accepts it vacuously — the `void_t<…>` pattern
// is deduced against the primary's defaulted `void` arg, which
// binds nothing and rejects nothing — and the SFINAE spec then
// shadows the pointer spec (whose shorter arg list only matches via
// the caller's truncated-arity retry, which never runs once a match
// is found). CB-97 / #99.
//
// Deliberately one-sided: only bindings that CANNOT have members
// (builtins, pointers, references, arrays, function types) reject.
// A class binding that happens to lack the member is left to the
// existing machinery rather than risking a false rejection here.
// #735: the class half of the same certainty. A binding that names a
// CONCRETE class (resolver-pinned, not a template) with no bases and
// no direct member of that name cannot acquire one later — so
// `decltype(&T::foo)` / `typename T::type` with `T = Y` is a
// substitution failure and the detection spec must not match. Class
// templates, classes with bases and unpinned names all stay "maybe"
// and fall through to the old behaviour.
// #746: the same certainty for a class-template INSTANCE binding.
// `alloc_pointer<A, void_t<typename A::pointer>>` is asked about
// `A = allocator<N>` — a TemplateId, which the NameRef arm above
// cannot judge, so the spec matched vacuously and
// `allocator_traits<allocator<N>>::pointer` resolved to a member
// that does not exist. Whether a member is DECLARED does not depend
// on the template arguments, so the primary template's own member
// scope answers it — provided nothing can substitute a different
// body: no specialisations registered against the primary, and no
// bases (same conservatism as the NameRef arm). Needs the
// SymbolTable for the specialisation check; a null one declines.
const Declaration* pinned_decl(const Node& n);

bool template_instance_lacks_member(const Node& bound,
                                    std::string_view member,
                                    const SymbolTable* st) {
    if (!st || bound.kind != NodeKind::TemplateId) return false;
    if (bound.children.empty() || !bound.children[0]) return false;
    // The template NAME of the instance. Must go through
    // `pinned_decl`: for a QUALIFIED head the resolver pins the
    // `QualifiedName` node ITSELF, leaving its trailing `NameRef`
    // unpinned — `(QualifiedName -> allocator@54:1 (NameRef std)
    // (NameRef allocator))`. Peeling to the last child and reading
    // its `resolved_decl` therefore yielded null for every
    // namespace-qualified instance, so the gate declined and
    // `alloc_pointer<A, void_t<typename A::pointer>>` matched
    // `A = std::allocator<int>` vacuously — giving
    // `allocator_traits<...>::pointer` a member that does not exist.
    const Declaration* d = pinned_decl(*bound.children[0]);
    if (!d || d->kind != DeclKind::Type || !d->is_template
        || !d->bases.empty()) {
        return false;
    }
    if (!st->specializations_of(d).empty()) return false;
    const Scope* sc = class_scope_of(*d);
    if (!sc || sc->kind != ScopeKind::Class) return false;
    const auto* hit = sc->find_direct(member);
    return !hit || hit->empty();
}

// Follow `using` / `typedef` hops off a deduced binding. A binding
// arrives spelled the way the CALLER wrote it — `vector<N>::iterator`,
// not the `N*` it is a synonym for — and both the memberless test and
// the member lookup need the type it actually denotes
// ([dcl.typedef]/2).
const Node* peel_binding_aliases(const Node* n);

bool binding_provably_lacks_member(const Node& bound0,
                                   std::string_view member,
                                   const SymbolTable* st) {
    const Node* peeled = peel_binding_aliases(&bound0);
    const Node& bound = peeled ? *peeled : bound0;
    if (is_definitely_memberless(bound)) return true;
    if (member.empty()) return false;
    if (template_instance_lacks_member(bound, member, st)) return true;
    if (bound.kind != NodeKind::NameRef) return false;
    const Declaration* d = bound.resolved_decl;
    if (!d || d->kind != DeclKind::Type || d->is_template
        || !d->introduced_scope || !d->bases.empty()) {
        return false;
    }
    const Scope* sc = d->introduced_scope;
    if (sc->kind != ScopeKind::Class) return false;
    const auto* hit = sc->find_direct(member);
    return !hit || hit->empty();
}

bool pattern_needs_impossible_member(
        const Node& pattern,
        const std::unordered_set<std::string_view>& spec_tp,
        const SubstitutionMap& mapping,
        const SymbolTable* st) {
    if (pattern.kind == NodeKind::QualifiedName
        && pattern.children.size() >= 2
        && pattern.children[0]
        && pattern.children[0]->kind == NodeKind::NameRef
        && spec_tp.count(pattern.children[0]->text)) {
        auto it = mapping.find(pattern.children[0]->text);
        const Node* leaf = pattern.children[1].get();
        const std::string_view member =
            (pattern.children.size() == 2 && leaf
             && leaf->kind == NodeKind::NameRef) ? leaf->text
                                                  : std::string_view{};
        if (it != mapping.end() && it->second
            && binding_provably_lacks_member(*it->second, member, st)) {
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: impossible member ::%s on binding kind=%d\n",
                             std::string(member).c_str(), (int)it->second->kind);
            }
            return true;
        }
    }
    for (const auto& c : pattern.children) {
        if (c && pattern_needs_impossible_member(*c, spec_tp, mapping, st)) {
            return true;
        }
    }
    return false;
}

// ---- Substituted-pattern verification for a non-deduced context ----
//
// [temp.deduct]/5: a `typename P::member` pattern in a partial-spec
// argument is a NON-DEDUCED context — deduction binds nothing there.
// The pattern is not thereby satisfied: once every other position has
// deduced P, the pattern is SUBSTITUTED and the result must (a) be a
// valid type and (b) be the same type as the corresponding argument.
// `deduce_pattern` implements only the first half (bind nothing), so
// the pattern behaved as a WILDCARD and every detection-idiom spec
// matched every argument. `pattern_needs_impossible_member` above
// closed the narrow half of the hole — a binding that provably has no
// members at all — and the two below close the rest:
//
//   Missing member  `S<T, typename T::tag>` must not match `S<W,int>`
//                   when `W` is a class WITHOUT a `tag`.
//   Wrong type      `S<T, typename T::tag>` must not match `S<X,char>`
//                   when `X::tag` is `int`.
//
// Deliberately one-sided, like the oracle it extends: a verdict is
// only reached when the binding resolves to a class DEFINITION whose
// member scope can be read. Anything else stays Unknown and the spec
// keeps its pre-existing (permissive) treatment.
enum class MemberProbe { Found, Missing, Unknown };

// The Declaration a type-shape leaf was pinned to by the resolver.
const Declaration* pinned_decl(const Node& n) {
    if (n.kind == NodeKind::NameRef) return n.resolved_decl;
    if (n.kind == NodeKind::QualifiedName) {
        if (n.resolved_decl) return n.resolved_decl;
        if (!n.children.empty() && n.children.back()) {
            return n.children.back()->resolved_decl;
        }
    }
    return nullptr;
}

// Does `binding` have a member named `member`, and if it is a member
// TYPE, what does it name? `*out` is left null when the member exists
// but is not a type alias (a member function, say — the shape
// `decltype(&T::go)` keys on).
// Follow `using` / `typedef` hops off a deduced binding. A binding
// arrives spelled the way the CALLER wrote it — `vector<N>::iterator`,
// not the `N*` it is a synonym for — and both the memberless test and
// the member lookup below need the type it actually denotes
// ([dcl.typedef]/2). Without this the whole gate reads Unknown for
// every aliased iterator in std/ and the detection-idiom spec matched
// raw pointers vacuously.
const Node* peel_binding_aliases(const Node* n) {
    for (int i = 0; n && i < 8; ++i) {
        const Declaration* d = pinned_decl(*n);
        if (!d || !d->ast_node) return n;
        const Node& ad = *d->ast_node;
        const Node* target = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
            target = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl && !ad.children.empty()) {
            target = ad.children[0].get();
        }
        if (!target || target == n) return n;
        n = target;
    }
    return n;
}

MemberProbe probe_member(const Node& binding0, std::string_view member,
                         const Node** out) {
    if (out) *out = nullptr;
    const Node* peeled = peel_binding_aliases(&binding0);
    const Node& binding = peeled ? *peeled : binding0;
    if (is_definitely_memberless(binding)) return MemberProbe::Missing;
    const Declaration* d = pinned_decl(binding);
    if (!d || !d->ast_node) return MemberProbe::Unknown;
    // Only a class DEFINITION can answer; a template, a forward
    // declaration or an alias leaves the question open.
    if (d->is_template) return MemberProbe::Unknown;
    const Scope* cs = class_scope_of(*d);
    if (!cs) return MemberProbe::Unknown;
    const auto* hit = cs->find_direct(member);
    if (!hit || hit->empty()) return MemberProbe::Missing;
    if (out) {
        for (const Declaration* md : *hit) {
            if (!md || !md->ast_node) continue;
            const Node& ad = *md->ast_node;
            if (ad.kind == NodeKind::UsingAliasDecl
                && ad.children.size() >= 2 && ad.children[1]) {
                *out = ad.children[1].get();
                break;
            }
            if (ad.kind == NodeKind::TypedefDecl
                && !ad.children.empty() && ad.children[0]) {
                *out = ad.children[0].get();
                break;
            }
        }
    }
    return MemberProbe::Found;
}

// `P::member` where P is one of the spec's own template params.
const Node* dependent_member_root(const Node& n,
                                  const std::unordered_set<std::string_view>& spec_tp,
                                  std::string_view* member_out) {
    if (n.kind != NodeKind::QualifiedName || n.children.size() != 2) {
        return nullptr;
    }
    const Node* head = n.children[0].get();
    const Node* leaf = n.children[1].get();
    if (!head || !leaf) return nullptr;
    if (head->kind != NodeKind::NameRef || leaf->kind != NodeKind::NameRef) {
        return nullptr;
    }
    if (!spec_tp.count(head->text)) return nullptr;
    if (member_out) *member_out = leaf->text;
    return head;
}

// Try to match a single spec against the requested arg list. On
// success populates `out.spec_mapping` and `out.spec_mapping_storage`
// (for partial). Returns true on match.
//
// Mid-list pack handling: the spec's `specialization_args` list may
// contain at most one `PackExpansion(NameRef)` whose name binds to
// the spec's own pack template parameter. The pack pattern can be
// anywhere — head fixed-positions match user args [0..pack_pos);
// tail fixed-positions match user args at the end; the pack absorbs
// the middle. Multiple PackExpansion entries in the same spec arg-
// list are ill-formed.
// ---- #1030: undo the instantiator's default-arg fill on the ARG ----
//
// A partial specialization's PATTERN is never default-filled — it is
// part of a template declaration, and nothing instantiates it — while
// the REQUESTED argument reaching this matcher already is: CB-120's
// `build_mapping` and #845's `prefill_nested_arg_defaults` append the
// substituted trailing defaults into the use-site TemplateArgList in
// place, depth-first, BEFORE the spec pick runs. So
//
//   template<class T, class D = Del<T>> struct Box { … };
//   template<class T> struct Trait<Box<T>> { … };   // pattern: 1 arg
//   Trait<Box<int>>                                 // arg: 2 args
//
// missed on a pure ARITY mismatch (`Box<T>` vs `Box<int, Del<int>>`)
// and fell through to the primary — #1030, and the residue of the
// #1027 probe once #1029 fixed its alias legs (the alias `NP =
// Box<int>` peels to the very same filled TemplateId).
//
// [temp.class.spec.match]/2 reads the pattern with its own defaults
// completed, which is the same relation the other way round: strip
// from the ARG exactly what the instantiator put there. That keeps
// this a NODE reduction like the other `reduce_arg_once` legs — no
// new speller, no string patch — and it asks the ONE engine predicate
// (`template_arg_is_default_filled`, the same one
// `canonical::Defaults::Strip` uses) rather than re-deriving "was
// this defaulted".
//
// HAZARD (from the #1030 review): that predicate's pointer-set half,
// `default_filled_tids()`, is OVERLOADED — instantiate.cpp's
// `build_mapping` also inserts the PARENT TemplateId as its re-entry
// marker, a different meaning from "this ARG was synthesised". This
// leg asks the predicate on ARG nodes, so a trailing arg that is itself
// a filled TemplateId is in principle strippable as if synthesised. It
// does not fire today only because those markers sit on the transient
// CB-212 `deep_copy` that `ScopeCleaner` erases — a lifetime accident,
// not an invariant. Splitting the marker set from the synthesised set is
// the right fix (A8 of #1049); until then, keep this leg LAST.
//
// Cannot widen a match wrongly: only args the instantiator itself
// appended are dropped, a user-written `Box<int, Other>` keeps both,
// and `match_at` tries the direct match FIRST, so a pattern that
// spells the defaults out (`Trait<Box<T, Del<T>>>`) still matches the
// filled arg on the unreduced form.
//
// Walks the ORIGINAL and its `deep_copy` in parallel because the
// predicate's pointer-set half is keyed on the original node
// addresses (CB-120: the set is NOT propagated across `deep_copy`).
void strip_filled_args_parallel(const Node& orig, Node& copy,
                                bool& changed) {
    const std::size_t k =
        std::min(orig.children.size(), copy.children.size());
    for (std::size_t i = 0; i < k; ++i) {
        if (orig.children[i] && copy.children[i]) {
            strip_filled_args_parallel(*orig.children[i], *copy.children[i],
                                       changed);
        }
    }
    if (orig.kind != NodeKind::TemplateId) return;
    if (orig.children.size() < 2 || !orig.children[1]) return;
    if (orig.children[1]->kind != NodeKind::TemplateArgList) return;
    if (copy.children.size() < 2 || !copy.children[1]) return;
    if (copy.children[1]->kind != NodeKind::TemplateArgList) return;
    const auto& oargs = orig.children[1]->children;
    auto& cargs = copy.children[1]->children;
    std::size_t n = std::min(oargs.size(), cargs.size());
    while (n > 0 && oargs[n - 1]
           && template_arg_is_default_filled(*oargs[n - 1])) {
        --n;
    }
    while (cargs.size() > n) {
        cargs.pop_back();
        changed = true;
    }
}

// Cheap pre-test so the common case (nothing was filled) costs a walk
// instead of a `deep_copy`: this leg runs for every arg whose direct
// match failed, which is most of the candidate set.
bool has_default_filled_arg(const Node& n) {
    for (const auto& c : n.children) {
        if (c && has_default_filled_arg(*c)) return true;
    }
    if (n.kind != NodeKind::TemplateArgList) return false;
    return !n.children.empty() && n.children.back()
           && template_arg_is_default_filled(*n.children.back());
}

// nullptr when the argument carries no default-filled arg anywhere.
NodePtr strip_default_filled_args(const Node& arg) {
    if (!has_default_filled_arg(arg)) return nullptr;
    NodePtr copy = deep_copy(arg);
    if (!copy) return nullptr;
    bool changed = false;
    strip_filled_args_parallel(arg, *copy, changed);
    if (!changed) return nullptr;
    return copy;
}


// Does any NameRef (or TemplateId head) under `n` spell one of
// `names`? Used to refuse completing a spec's argument list with a
// primary default that is not self-contained — see
// `completed_spec_args`.
bool mentions_any_name(const Node& n,
                       const std::unordered_set<std::string_view>& names) {
    if ((n.kind == NodeKind::NameRef || n.kind == NodeKind::TemplateId)
        && !n.text.empty() && names.count(n.text)) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && mentions_any_name(*c, names)) return true;
    }
    return false;
}

// A partial specialisation's OWN argument list, COMPLETED from the
// primary's DEFAULT template arguments (#1280).
//
// [temp.spec.partial.match]/1 matches a partial specialisation against
// the template argument list of the specialization; like a use-site
// list, the spec's own list is completed from the primary's defaults
// first ([temp.arg]/9). For
//
//   template<class Iter, class = void> struct iterator_traits {};
//   template<class T>    struct iterator_traits<T*> { … };
//
// the spec's list IS `<T*, void>`, so it matches the request
// `iterator_traits<P*, void>` the instantiator built by filling that
// same `void` — and, being a full-length list, it also ORDERS against
// the other specialisations ([temp.spec.partial.order]), which is what
// `patterns_more_specialized` needs: that comparison answers false in
// BOTH directions on lists of different length, so an uncompleted short
// spec next to a longer one left `select_specialization` with no unique
// winner and the PRIMARY was instantiated silently. Completing the list
// HERE, once, feeds both the match and the ordering; before this the
// arity test rejected the short spec outright and everything reached
// through the empty primary answered nothing
// (`reverse_iterator<P*>::reference` → `member_return_type(…,
// "operator*")` → an untyped `auto& q = *rit;` / `auto& [a, b] = *rit;`
// and a Placeholder at every downstream use).
//
// Three deliberate limits keep this from ever turning a match into a
// non-match:
//  * never past `limit` (the requested list's length) — a request may
//    itself be short (`tuple_size<T>`), and padding the spec beyond it
//    would break a match that works today;
//  * a spec containing a PackExpansion absorbs the tail itself and is
//    left alone;
//  * a default that is not SELF-CONTAINED — it mentions a template
//    parameter of the primary (`class A = allocator<T>`, whose `T`
//    belongs to the primary's list and is bound by nothing here) or,
//    by coincidence of spelling, one of the spec's own parameters
//    (which would DEDUCE against the request instead of being compared
//    to it) — stops the completion, and the spec keeps missing a
//    default-filled request exactly as before.
// Top-level analogue of #1030's `strip_default_filled_args`, which does
// the same one level down inside a single argument.
std::vector<const Node*> completed_spec_args(const Declaration& primary,
                                             const Declaration& spec,
                                             std::size_t limit) {
    std::vector<const Node*> args;
    if (!spec.specialization_args) return args;
    const Node& spec_args = *spec.specialization_args;
    bool has_pack = false;
    for (const auto& c : spec_args.children) {
        args.push_back(c.get());
        if (c && c->kind == NodeKind::PackExpansion) has_pack = true;
    }
    if (has_pack || args.size() >= limit) return args;
    const Node* prim_params = nullptr;
    if (primary.template_decl_node
        && !primary.template_decl_node->children.empty()
        && primary.template_decl_node->children[0]
        && primary.template_decl_node->children[0]->kind
               == NodeKind::TemplateParamList) {
        prim_params = primary.template_decl_node->children[0].get();
    }
    if (!prim_params) return args;
    std::unordered_set<std::string_view> opaque = spec_type_params(spec);
    for (std::string_view n : spec_type_params(primary)) opaque.insert(n);
    for (std::size_t i = args.size(); i < limit; ++i) {
        if (i >= prim_params->children.size()) break;
        if (!prim_params->children[i]) break;
        const Node* defv = ast_helpers::template_param_default(*prim_params->children[i]);
        if (!defv) break;
        if (mentions_any_name(*defv, opaque)) break;
        args.push_back(defv);
    }
    return args;
}

bool try_match_spec(SymbolTable& st,
                    const Declaration& primary,
                    const Declaration& spec,
                    const std::vector<const Node*>& requested_args,
                    SpecMatch& out) {
    if (!spec.specialization_args) return false;
    const Node& spec_args = *spec.specialization_args;
    if (spec_args.kind != NodeKind::TemplateArgList) return false;
    auto spec_tp = spec_type_params(spec);

    // The spec's argument list as the standard sees it: written args
    // plus the primary's defaults (#1280). Identical to
    // `spec_args.children` whenever nothing is completable, and the
    // SAME list `select_specialization` orders on.
    const std::vector<const Node*> args =
        completed_spec_args(primary, spec, requested_args.size());

    // Locate at most one PackExpansion in spec args.
    std::size_t pack_pos = SIZE_MAX;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i]) return false;
        if (args[i]->kind == NodeKind::PackExpansion) {
            if (pack_pos != SIZE_MAX) return false;  // multiple packs
            pack_pos = i;
        }
    }

    if (pack_pos == SIZE_MAX) {
        // No pack in spec — arity must match exactly. The completed
        // list already carries the default-filled positions, so this
        // is the same test it always was.
        if (args.size() != requested_args.size()) return false;
    } else {
        // head + tail = args.size() - 1; need at least that many.
        if (requested_args.size() < args.size() - 1) {
            return false;
        }
    }

    const std::size_t head_count =
        (pack_pos == SIZE_MAX) ? args.size() : pack_pos;
    const std::size_t tail_count =
        (pack_pos == SIZE_MAX) ? 0
                                : (args.size() - pack_pos - 1);

    // Peel a single using-alias / typedef hop off a NameRef arg.
    // Mirrors the standard's typedef-equivalence rule: spec match
    // against `numeric_limits<size_t>` succeeds when the
    // user-written spec is `numeric_limits<unsigned long>` and
    // `size_t = unsigned long`. Uses the resolver-pinned
    // `resolved_decl` chain so the SymbolTable doesn't need to
    // be threaded down. Returns nullptr when no peel was applied.
    //
    // Also handles the `decltype(sizeof(...))` → `unsigned long`
    // shape used by `cstddef`'s `using size_t =
    // decltype(sizeof(0));` declaration. Synthesised storage is
    // appended to `out.mapping_storage` so the returned
    // `BuiltinType` stays alive for the rest of the match.
    auto peel_alias_once = [&](const Node& n) -> const Node* {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName
            && !n.children.empty() && n.children.back()) {
            d = n.children.back()->resolved_decl;
        }
        if (!d || !d->ast_node) return nullptr;
        const Node& ad = *d->ast_node;
        const Node* target = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl
            && ad.children.size() >= 2 && ad.children[1]) {
            target = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl
                   && ad.children.size() >= 2 && ad.children[0]) {
            target = ad.children[0].get();
        }
        if (!target) return nullptr;
        // `decltype(sizeof(X))` / `decltype(sizeof X)` produces the
        // `size_t` integer type, which cpplet treats as `unsigned
        // long`. Synthesise the BuiltinType so the spec picker can
        // match `numeric_limits<unsigned long>` against
        // `numeric_limits<size_t>` end-to-end.
        if (target->kind == NodeKind::DecltypeExpr
            && !target->children.empty()
            && target->children[0]
            && (target->children[0]->kind == NodeKind::SizeofExpr
                 || target->children[0]->kind == NodeKind::SizeofType)) {
            auto syn = std::make_unique<Node>();
            syn->kind = NodeKind::BuiltinType;
            syn->keyword_id = KeywordId::Int;
            syn->type_modifiers = kTypeModUnsigned | kTypeModLong;
            syn->start_loc = target->start_loc;
            syn->end_loc = target->end_loc;
            const Node* raw = syn.get();
            out.mapping_storage.push_back(std::move(syn));
            return raw;
        }
        return target;
    };
    // Compare two type-shape leaves by their resolver-pinned
    // Declaration when both have one. Lets an explicit spec
    // declared inside `std` reference a nested-namespace type by
    // its in-scope path (`execution::sequenced_policy`) match a
    // call-site arg written fully qualified
    // (`std::execution::sequenced_policy`). Without this the
    // structural `types_equal` rejects the pair on a children
    // count mismatch and the trait collapses to the primary.
    auto leaf_decl = [](const Node& n) -> const Declaration* {
        if (n.kind == NodeKind::NameRef) return n.resolved_decl;
        if (n.kind == NodeKind::QualifiedName) {
            // The resolver pins the QualifiedName itself when the
            // full path resolves; the leaf NameRef may stay
            // unpinned (its name alone is ambiguous outside the
            // qualified context). Prefer the outer node, fall
            // back to the leaf.
            if (n.resolved_decl) return n.resolved_decl;
            if (!n.children.empty() && n.children.back()) {
                return n.children.back()->resolved_decl;
            }
        }
        return nullptr;
    };
    auto same_decl = [&](const Node& a, const Node& b) -> bool {
        const Declaration* da = leaf_decl(a);
        const Declaration* db = leaf_decl(b);
        if (!da || !db) return false;
        if (da == db) return true;
        if (da->ast_node && da->ast_node == db->ast_node) return true;
        return false;
    };
    // ---- Non-canonical template ARGUMENT reduction (#893, #899) ----
    //
    // Both branches below match a requested argument against the
    // spec's pattern by SHAPE. Three spellings denote a type or a
    // value WITHOUT being in that shape, and each one silently missed
    // its specialization and fell through to the primary:
    //
    //   S<1+1>          a converted constant expression, not the
    //                   literal `2` an explicit spec spells
    //                   ([temp.arg.nontype]/1)                  #899
    //   K<decltype(y)>  the declared type of an id-expression, not
    //                   the `int&` a `T&` partial spec matches
    //                   ([dcl.type.decltype]/1.1)               #893
    //   K<R>, R = int&  an alias; typedef equivalence makes it the
    //                   SAME type as `int&` ([dcl.typedef]/2)   #893
    //
    // The alias hop already existed, but ONLY on the explicit-spec
    // branch — a partial spec never saw a peeled arg at all.
    //
    // `reduce_arg_once` performs ONE hop; `match_at` retries the
    // (otherwise unchanged) matcher on the reduced form. The
    // reduction is therefore purely additive — it runs only after a
    // direct match already failed, so it can turn a NON-match into a
    // match but never the reverse.
    //
    // NOT a spelling change: this reduces AST NODES for structural
    // spec matching and touches neither `canonical::spell` (type
    // identity) nor overload.cpp's `spell_tid_canonical` (scope-walk
    // path components). It moves this matcher INTO agreement with the
    // registry key, which already reduces all three shapes — via
    // `canonical::spell`'s `eval_const_nttp` / `DecltypeExpr` /
    // `peel_alias_target` legs and `alias_reduce_hook`. Key and spec
    // pick previously disagreed, which is why a missed spec was
    // silent rather than a missing symbol.
    auto reduce_arg_once = [&](const Node& a) -> const Node* {
        // c6f4 (#1496 family 4) — FIRST the reduction the registry
        // KEY applies at every argument position (`alias_reduce_hook`,
        // instantiate.cpp: an alias-template-id, a `decltype(expr)` of
        // any non-dependent operand via #1203's `infer_decltype_type`,
        // a plain alias naming a class-template-id), THEN the older
        // one-hop legs below. With only those, `iterator_traits<
        // iterator_t<V>>` / `iterator_traits<decltype(ranges::begin(
        // declval<V&>()))>` was KEYED `iterator_traits<int*, void>`
        // but matched no `iterator_traits<T*>` partial spec — the
        // alias-template-id and the compound `decltype` have no
        // one-hop form — so the instance body came from the empty
        // PRIMARY and `difference_type` (hence every `range_
        // difference_t<V>`) went untyped. Key and pick now reduce the
        // argument through one function. Still additive: this runs
        // only after the direct match failed.
        if (NodePtr t = alias_reduce_hook(st)(a)) {
            const Node* raw = t.get();
            out.mapping_storage.push_back(std::move(t));
            return raw;
        }
        if (const Node* t = decltype_declared_type(a)) return t;
        if (const Node* t = peel_alias_once(a)) return t;
        // A non-type argument written as a constant EXPRESSION.
        // Routed through the pipeline's own evaluator — the very
        // function `fold_template_arg_constants` applies to this same
        // arg list, one pipeline pass LATER than the variable-template
        // fold that asks this matcher for its verdict (#899).
        const bool bare_literal =
            (a.kind == NodeKind::IntegerLit || a.kind == NodeKind::BoolLit)
            && a.type_modifiers == 0;
        if (!bare_literal) {
            if (NodePtr folded = semantics::try_fold_constant(a)) {
                const Node* raw = folded.get();
                out.mapping_storage.push_back(std::move(folded));
                return raw;
            }
        }
        // #1030 — LAST, so every existing reduction keeps priority:
        // undo the instantiator's default-arg fill so a pattern that
        // spells only the non-defaulted prefix (`Box<T>`) can still
        // deduce against `Box<int, Del<int>>`. See
        // `strip_default_filled_args` above.
        if (NodePtr stripped = strip_default_filled_args(a)) {
            const Node* raw = stripped.get();
            out.mapping_storage.push_back(std::move(stripped));
            return raw;
        }
        return nullptr;
    };
    auto match_once = [&](const Node& pattern, const Node& arg) -> bool {
        if (spec_tp.empty()) {
            // Explicit spec — literal equality.
            if (types_equal(pattern, arg)) return true;
            return same_decl(pattern, arg);
        }
        // `deduce_pattern_public` writes into `out.spec_mapping` /
        // `out.spec_pack_mapping` as it goes, so a FAILED attempt can
        // leave a partial binding behind. Snapshot and restore, or
        // the retry on the reduced arg is judged against the rejected
        // attempt's leftovers (`T` already pinned to the unreduced
        // `decltype(y)`, then rejected as inconsistent with `int`).
        SubstitutionMap saved_map = out.spec_mapping;
        SubstitutionPackMap saved_pack = out.spec_pack_mapping;
        if (deduce_pattern_public(pattern, arg, spec_tp,
                                   out.spec_mapping,
                                   out.mapping_storage,
                                   /*strict_partial_spec=*/true,
                                   &out.spec_pack_mapping)) {
            return true;
        }
        out.spec_mapping = std::move(saved_map);
        out.spec_pack_mapping = std::move(saved_pack);
        return false;
    };
    auto match_at = [&](const Node& pattern, const Node& arg) -> bool {
        if (match_once(pattern, arg)) return true;
        if (g_dbg_spec) {
            std::fprintf(stderr, "spec-match: direct miss pattern kind=%d arg kind=%d\n",
                         (int)pattern.kind, (int)arg.kind);
        }
        const Node* cur = &arg;
        for (int depth = 0; depth < 4; ++depth) {
            const Node* reduced = reduce_arg_once(*cur);
            if (!reduced || reduced == cur) break;
            cur = reduced;
            if (match_once(pattern, *cur)) return true;
        }
        return false;
    };

    // Head positions.
    for (std::size_t i = 0; i < head_count; ++i) {
        if (!match_at(*args[i], *requested_args[i])) return false;
    }
    // Tail positions.
    if (tail_count > 0) {
        const std::size_t tail_base = requested_args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            if (!match_at(*args[pack_pos + 1 + k],
                          *requested_args[tail_base + k])) return false;
        }
    }
    // Pack position: collect middle args into the spec's pack mapping.
    if (pack_pos != SIZE_MAX) {
        const std::string_view spec_pack_name =
            spec_pack_template_name(spec);
        if (spec_pack_name.empty()) return false;
        // PackExpansion pattern's child is the per-element pattern.
        // For the common case `Ts...` the pattern is the bare pack
        // name; pattern matching at each element via deduce_pattern
        // covers more complex shapes like `T*...` if they appear.
        const Node& pack_pattern_holder = *args[pack_pos];
        if (pack_pattern_holder.children.empty()) return false;
        const Node& elem_pattern = *pack_pattern_holder.children[0];
        // For each middle arg, run a per-element deduction. The pack
        // template name accumulates element bindings in pack_mapping
        // (a side-table not yet plumbed through SpecMatch; we use
        // spec_mapping's flat keyspace for now and rely on substitute
        // expanding pack-name references at template-pack call sites).
        std::vector<const Node*> pack_elements;
        const std::size_t pack_end = requested_args.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            SubstitutionMap dummy_map;
            std::vector<NodePtr> dummy_storage;
            if (spec_tp.empty()) {
                // Explicit spec with PackExpansion shouldn't really
                // happen (explicit specs have no template params, so
                // PackExpansion's pack ref would dangle). Require
                // literal type-eq nonetheless.
                if (!types_equal(elem_pattern, *requested_args[i])) {
                    return false;
                }
            } else {
                // Pattern-match this single element against the
                // pack-pattern; the deduced bindings flow into a
                // throwaway map (per-iteration), but for simple cases
                // (`Ts...` where pattern == pack name), the matching
                // pattern itself is the pack name → the element is
                // recorded into our local list directly.
                if (elem_pattern.kind == NodeKind::NameRef
                    && elem_pattern.text == spec_pack_name) {
                    // Direct case: bare pack-name pattern. The
                    // element is the type itself.
                    pack_elements.push_back(requested_args[i]);
                } else {
                    // Complex pattern (e.g. `Ts*...`): per-element
                    // deduction. #355: the pack name binds PER
                    // ELEMENT, so it must not land in the scalar
                    // spec_mapping — the second element's binding
                    // (Ts=int after Ts=char) clashed there and
                    // rejected the whole spec; and the pack element
                    // recorded was the raw requested arg (char*),
                    // not the deduced pointee (char). Deduce into a
                    // scratch map seeded with the current non-pack
                    // bindings (cross-element consistency for any
                    // fixed params in the pattern), then pull the
                    // pack's element binding out.
                    SubstitutionMap elem_map = out.spec_mapping;
                    if (!deduce_pattern_public(elem_pattern,
                                                *requested_args[i],
                                                spec_tp,
                                                elem_map,
                                                out.mapping_storage,
                                                /*strict_partial_spec=*/true)) {
                        return false;
                    }
                    auto it_elem = elem_map.find(spec_pack_name);
                    if (it_elem == elem_map.end()) return false;
                    pack_elements.push_back(it_elem->second);
                    // Non-pack params deduced inside the pattern
                    // stay shared across elements — merge them back.
                    for (const auto& kv : elem_map) {
                        if (kv.first == spec_pack_name) continue;
                        out.spec_mapping[kv.first] = kv.second;
                    }
                }
            }
        }
        // Record pack bindings into spec_mapping as a single
        // "stub" mapping so downstream substitute() picks it up via
        // pack expansion. We additionally store them into
        // out.spec_mapping_storage to keep them alive — but the
        // SpecMatch doesn't yet have a pack-mapping field. Stash
        // them on the SubstitutionMap is wrong, so we instead use
        // a parallel SubstitutionPackMap (added to SpecMatch).
        // Record (possibly empty) pack binding so the all-bound
        // check downstream sees the pack as satisfied.
        auto& slot = out.spec_pack_mapping[spec_pack_name];
        for (const Node* e : pack_elements) slot.push_back(e);
    }

    // Every non-pack spec template param must end up bound.
    for (std::string_view name : spec_tp) {
        if (out.spec_mapping.count(name)) continue;
        if (out.spec_pack_mapping.count(name)) continue;
        return false;
    }
    // Substitution-failure gate: reject the spec when its own
    // pattern demands a nested member off a binding that provably
    // has none. See `pattern_needs_impossible_member`.
    for (const Node* sa : args) {
        if (sa && pattern_needs_impossible_member(*sa, spec_tp,
                                                   out.spec_mapping, &st)) {
            return false;
        }
    }
    // #746 — [temp.deduct]/5 consistency for a TOP-LEVEL argument
    // spelled exactly `typename P::m`. Deduction skipped it (a
    // non-deduced context binds nothing), so without this the pattern
    // is a wildcard that matches any argument in that slot:
    // `S<T, typename T::tag>` matched `S<X, char>` as happily as
    // `S<X, int>`. Once P is bound the pattern names ONE type; it must
    // be the argument's. Only fires when the member resolves to a type
    // alias off a class definition — every other shape stays Unknown
    // and keeps the permissive behaviour.
    auto dependent_arg_agrees = [&](const Node& pattern,
                                    const Node& arg) -> bool {
        // `decltype(void(expr))` — the value-discard cast's type is
        // `void` no matter WHAT `expr` is, so this one dependent
        // pattern names a known type without substituting anything.
        // The detection idiom writes exactly this shape
        // (`HasGo<T, decltype(void(&T::go))>`), and deduce.cpp treats
        // a dependent `decltype` as a non-deduced WILDCARD, so
        // without this row `HasGo<X, int>` matched the spec as
        // happily as `HasGo<X, void>`. Every other `decltype`
        // operand still needs an expression typer this matcher does
        // not have, and stays permissive.
        if (pattern.kind == NodeKind::DecltypeExpr
            && pattern.children.size() == 1 && pattern.children[0]
            && pattern.children[0]->kind == NodeKind::CallExpr
            && !pattern.children[0]->children.empty()
            && pattern.children[0]->children[0]
            && pattern.children[0]->children[0]->kind
                   == NodeKind::BuiltinType
            && pattern.children[0]->children[0]->keyword_id
                   == KeywordId::Void) {
            const Node* cur = &arg;
            for (int depth = 0; depth < 5; ++depth) {
                if (cur->kind == NodeKind::BuiltinType
                    && cur->keyword_id == KeywordId::Void) {
                    return true;
                }
                const Node* reduced = reduce_arg_once(*cur);
                if (!reduced || reduced == cur) break;
                cur = reduced;
            }
            return false;
        }
        std::string_view member;
        const Node* head = dependent_member_root(pattern, spec_tp, &member);
        if (!head) return true;
        auto it = out.spec_mapping.find(head->text);
        if (it == out.spec_mapping.end() || !it->second) return true;
        const Node* target = nullptr;
        if (probe_member(*it->second, member, &target) != MemberProbe::Found) {
            return true;  // Missing is handled above; Unknown stays open.
        }
        if (!target) return true;  // Member exists but is not a type.
        const Node* cur = &arg;
        for (int depth = 0; depth < 5; ++depth) {
            if (types_equal(*target, *cur)) return true;
            if (same_decl(*target, *cur)) return true;
            const Node* reduced = reduce_arg_once(*cur);
            if (!reduced || reduced == cur) break;
            cur = reduced;
        }
        return false;
    };
    for (std::size_t i = 0; i < head_count; ++i) {
        if (!dependent_arg_agrees(*args[i],
                                  *requested_args[i])) {
            return false;
        }
    }
    if (tail_count > 0) {
        const std::size_t tail_base = requested_args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            if (!dependent_arg_agrees(*args[pack_pos + 1 + k],
                                      *requested_args[tail_base + k])) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

SpecMatch select_specialization(SymbolTable& st,
                                 const Declaration& primary,
                                 const std::vector<const Node*>& requested_args) {
    SpecMatch none;
    const auto& specs = st.specializations_of(&primary);
    if (g_dbg_spec) {
        std::fprintf(stderr, "spec-match: select for %s: %zu specs, %zu requested\n",
                     std::string(primary.name).c_str(), specs.size(), requested_args.size());
    }
    if (specs.empty()) return none;

    struct Candidate {
        Declaration* spec;
        SpecMatch match;
    };
    std::vector<Candidate> matches;
    for (Declaration* spec : specs) {
        Candidate cand;
        cand.spec = spec;
        if (try_match_spec(st, primary, *spec, requested_args, cand.match)) {
            matches.push_back(std::move(cand));
        }
    }
    if (matches.empty()) return none;
    if (matches.size() == 1) {
        SpecMatch out;
        out.spec = matches.front().spec;
        out.spec_mapping = std::move(matches.front().match.spec_mapping);
        out.spec_pack_mapping = std::move(matches.front().match.spec_pack_mapping);
        out.mapping_storage = std::move(matches.front().match.mapping_storage);
        return out;
    }

    // Multiple matches → partial ordering tie-break.
    // The lists ordered here are the COMPLETED ones the match used
    // (#1280) — `patterns_more_specialized` answers false in BOTH
    // directions on lists of different length, so a spec written
    // shorter than the primary's parameter list (`C<X*>` against
    // `template<class T, class U = void> struct C`) would tie with
    // every longer one, `winner` would stay unset, and the PRIMARY
    // would be instantiated for a program that has an unambiguously
    // best specialisation ([temp.spec.partial.order]).
    std::vector<std::vector<const Node*>> spec_args_cache(matches.size());
    std::vector<std::unordered_set<std::string_view>> spec_tp_cache(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
        spec_args_cache[i] =
            completed_spec_args(primary, *matches[i].spec,
                                requested_args.size());
        spec_tp_cache[i] = spec_type_params(*matches[i].spec);
    }

    std::size_t winner = SIZE_MAX;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        bool dominates_all = true;
        for (std::size_t j = 0; j < matches.size(); ++j) {
            if (i == j) continue;
            if (!patterns_more_specialized(spec_args_cache[i], spec_tp_cache[i],
                                            spec_args_cache[j], spec_tp_cache[j])) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            if (winner != SIZE_MAX) {
                return none;
            }
            winner = i;
        }
    }
    if (winner == SIZE_MAX) return none;
    SpecMatch out;
    out.spec = matches[winner].spec;
    out.spec_mapping = std::move(matches[winner].match.spec_mapping);
    out.spec_pack_mapping = std::move(matches[winner].match.spec_pack_mapping);
    out.mapping_storage = std::move(matches[winner].match.mapping_storage);
    return out;
}
