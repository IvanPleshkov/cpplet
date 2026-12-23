#include "semantics/specialize.h"
#include "semantics/fold_variable_templates.h"

#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/default_args.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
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

// #3268 — the one-sided mismatch proofs of `try_match_spec_list`'s
// non-dependent qualified-pattern arm for a member ALIAS (or a pinned
// class / enumeration) of an instance. `g_member_alias_proofs_on` switches them off
// for `select_specialization`'s base-behaviour re-run; `g_member_alias_proof_cuts`
// counts the candidates they removed.
bool g_member_alias_proofs_on = true;
long g_member_alias_proof_cuts = 0;
bool member_alias_proof_cut() {
    ++g_member_alias_proof_cuts;
    return false;
}

// c6f4b3 (R4c) — how many `reduce_arg_once` hops ONE argument may take
// before the matcher gives up on it. The legs are all descents — an
// alias peel ([dcl.typedef]/2: an alias IS the type it names), the
// declared type of a `decltype` operand, the body of an alias
// template, a folded constant, a default-arg strip / fill — so the
// chain ends by itself (the alias graph is acyclic; the one pair that
// could in principle alternate, strip then fill, is what the backstop
// guards — over tests/std/{ranges,iterator,algorithm} it never cut and
// the deepest chain was EIGHT hops); the number is a BACKSTOP, not a
// policy. It used to be a policy: three
// loops with private budgets (4 / 5 / 5) cut a legitimate chain
// silently. `iterator_traits<__iter>` with `__iter = iterator_t<
// vector<int>>` is six hops — `__iter` -> `iterator_t<…>` ->
// `decltype(ranges::begin(declval<…&>()))` -> `vector::iterator` ->
// `pointer` -> `allocator_traits<…>::pointer` -> `int*` — so the
// `T*` spec was never tried, the instance came from the EMPTY primary
// and every `difference_type` / `range_difference_t<V>` of a view
// over a vector went untyped (take_drop_view 53, pipe_syntax 30,
// reverse_view 14 census sites), while one hop fewer (`int* begin()`)
// matched. A cut is reported under CPPLET_DBG_SFINAE only (without the knob it is as silent as the old 4-hop cut was — making it loud is a follow-up).
// The constant itself lives in specialize.h (`kArgReductionBackstop`),
// so every reduction chain of the same kind shares the ONE backstop.

void note_arg_reduction_cut(const char* where) {
    if (g_dbg_spec) {
        std::fprintf(stderr,
                     "spec-match: reduction backstop (%d hops) cut in %s\n",
                     kArgReductionBackstop, where);
    }
}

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
        } else if (p->kind == NodeKind::TemplateTemplateParam) {
            // `template<template<class, class...> class A, class T,
            // class... Args> struct S<A<T, Args...>>` — `A` is
            // deduced from the argument's template name
            // ([temp.deduct.type]/8-9, [temp.class.spec.match]/2),
            // exactly as the per-call path registers it (deduce.cpp
            // #683); `deduce_pattern`'s TemplateId branch binds it.
            const std::string_view nm = ast_helpers::template_param_name(*p);
            if (!nm.empty()) out.insert(nm);
        }
    }
    return out;
}

// The spec's parameter packs that `pattern`, the pattern of a pack
// expansion, expands ([temp.variadic]/5): `R` for `<Tu<A...>, R...>`, `A` and
// `B` for `<pair<A, B>...>`. A pack inside a nested expansion belongs to that
// one.
void collect_expanded_packs(const Node& pattern, const std::unordered_set<std::string_view>& packs,
                            std::vector<std::string_view>& out) {
    if (pattern.kind == NodeKind::PackExpansion) return;
    if (pattern.kind == NodeKind::NameRef && packs.count(pattern.text)
        && std::find(out.begin(), out.end(), pattern.text) == out.end()) {
        out.push_back(pattern.text);
    }
    for (const auto& c : pattern.children) {
        if (c) collect_expanded_packs(*c, packs, out);
    }
}

std::vector<std::string_view> expanded_spec_packs(const Declaration& spec, const Node& pattern) {
    std::vector<std::string_view> out;
    if (!spec.template_decl_node || spec.template_decl_node->children.empty()
        || !spec.template_decl_node->children[0]
        || spec.template_decl_node->children[0]->kind != NodeKind::TemplateParamList) {
        return out;
    }
    std::unordered_set<std::string_view> packs;
    for (const auto& p : spec.template_decl_node->children[0]->children) {
        if (!p || !p->is_pack) continue;
        // `class... T`, `template<class> class... T`: the name is a child, the
        // last one for a non-type parameter.
        for (const auto& c : p->children) {
            if (c && c->kind == NodeKind::NameRef) {
                if (p->kind != NodeKind::TemplateNonTypeParam || c == p->children.back()) packs.insert(c->text);
            }
        }
    }
    collect_expanded_packs(pattern, packs, out);
    return out;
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


// c6f1p — the other direction of #1030: a TemplateId written SHORT,
// relying on its template's defaults (`CT<D<long, int>, D<long>>`, or
// std/chrono's `seconds` = `duration<int64_t>` against
// `common_type<duration<R1, P1>, duration<R2, P2>>`). [temp.arg]/9: a
// template-id's argument list IS completed from its template's
// defaults, so `D<long>` and `D<long, char>` are one type and a
// pattern that spells every parameter must match either. The
// instantiator performs that completion on a use site only when THAT
// TemplateId is itself requested (instantiate.cpp `build_mapping`
// appends the filled args in place); a TemplateId sitting inside the
// argument list of the template being SELECTED is not requested yet,
// so the matcher saw the written, short list and deduction missed on
// the pure ARITY mismatch — the generic spec was instantiated instead.
//
// A NODE reduction like the other `reduce_arg_once` legs, on a copy
// (the use site is never mutated here): every short TemplateId in the
// arg — at ANY depth, like #1030's strip — gets its missing tail from
// the primary's parameter list, each default substituted with the
// bindings of the parameters before it ([temp.param]/15) through the
// ONE default-arg core (`fill_default_arg`, default_args.h), read with
// the ONE default reader (`template_param_default`). A TemplateId
// whose completion is not possible — an unpinned head, a head that is
// not a class template, a pack expansion in the written list, a pack
// parameter that is not the LAST one, a missing parameter with no
// default — is left exactly as written. A TRAILING parameter pack
// (#2128) is no obstacle: the parameters BEFORE it are completed from
// their defaults and the pack takes the zero arguments that are left
// ([temp.arg]/9 + [temp.variadic]/1 — `template<class T, class A =
// int, class... R> struct PK`: `PK<int>` IS `PK<int, int>`); a list
// that already reaches the pack (`PK<int, long, char>`) has nothing to
// complete. Additive: `match_at` tries the direct match first, so a
// pattern that itself spells only the prefix (`Trait<Box<T>>`) keeps
// matching the unfilled arg.
const Declaration* class_template_primary_of(const Node& head) {
    const Declaration* prim = head.resolved_decl;
    if (!prim && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        prim = head.children.back()->resolved_decl;
    }
    if (prim && prim->specialization_of) prim = prim->specialization_of;
    if (!prim || !prim->ast_node || !prim->template_decl_node
        || prim->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return prim;
}

bool mentions_any_name(const Node& n,
                       const std::unordered_set<std::string_view>& names);
bool has_short_arg_list(const Node& n);

// How many of a primary's template parameters a written list must reach
// before nothing is left to complete: every parameter, or every one but
// a TRAILING pack (which takes the remaining zero or more arguments —
// it has no default to fill). A pack anywhere else, or a null
// parameter, is a list this completer does not model: npos, and the
// caller leaves the TemplateId as written. One answer for both
// `has_short_arg_list` (the pre-test) and `fill_short_arg_list`.
std::size_t completable_param_count(
        const ChildList& params) {
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (!params[i]) return std::string::npos;
        if (params[i]->is_pack) {
            return i + 1 == params.size() ? i : std::string::npos;
        }
    }
    return params.size();
}

// Completes THIS TemplateId's own list (children are handled by the
// caller's walk). True when it appended anything.
//
// `opaque` (c6f1p round 4) is set when the TemplateId sits in a
// partial specialisation's PATTERN: the names there that the matcher
// DEDUCES (the spec's own type parameters) are matched by spelling,
// so a default that mentions one of them by coincidence — not as a
// parameter of THIS template, which the substitution replaces with
// the written argument — would be read as the spec's parameter. Such
// a default stops the completion, exactly as `completed_spec_args`
// stops its top-level one.
bool fill_short_arg_lists_rec(
    Node& n, const std::unordered_set<std::string_view>* opaque, const target::TargetInfo& ti,
    int depth = 0);

// c6f1p round 5 — a filled default is an argument like any written
// one, and [temp.arg]/9 completes it too: `U = D<T>` fills `D<X>`, which
// is short again. The tail is completed by the SAME recursion before it
// is bound (a later default may name it: `V = E<U>`), so completion is a
// fixpoint at every depth, not one post-order pass over the written
// children. `depth` counts nested default expansions; a chain deeper
// than the guard is refused (the list is left as written), which is
// where a default naming its own template (`template<class T, class U>
// struct W; template<class T, class U = W<T>> struct W`) would
// otherwise recurse forever.
constexpr int kMaxDefaultTailDepth = 32;

bool fill_short_arg_list(Node& tid,
                         const std::unordered_set<std::string_view>* opaque,
                         int depth, const target::TargetInfo& ti) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Declaration* prim = class_template_primary_of(*tid.children[0]);
    if (!prim) return false;
    const Node& td = *prim->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = td.children[0]->children;
    auto& list = tid.children[1]->children;
    const std::size_t n_written = list.size();
    const std::size_t n_complete = completable_param_count(params);
    if (n_complete == std::string::npos || n_written >= n_complete) {
        return false;
    }
    std::unordered_set<std::string_view> foreign;
    if (opaque && !opaque->empty()) {
        foreign = *opaque;
        for (const auto& p : params) {
            if (const Node* pn = ast_helpers::template_param_name_node(*p)) {
                foreign.erase(pn->text);
            }
        }
    }
    SubstitutionMap bindings;
    for (std::size_t k = 0; k < n_written; ++k) {
        if (!list[k] || list[k]->kind == NodeKind::PackExpansion) {
            return false;
        }
        const Node* pn = ast_helpers::template_param_name_node(*params[k]);
        if (pn) bindings[pn->text] = list[k].get();
    }
    std::vector<NodePtr> tail;
    for (std::size_t i = n_written; i < n_complete; ++i) {
        const Node* defv = ast_helpers::template_param_default(*params[i]);
        if (!defv) return false;
        if (!foreign.empty() && mentions_any_name(*defv, foreign)) {
            return false;
        }
        NodePtr filled = fill_default_arg(*defv, bindings, nullptr, tid, ti);
        if (!filled) return false;
        if (has_short_arg_list(*filled)) {
            if (depth >= kMaxDefaultTailDepth) return false;
            fill_short_arg_lists_rec(*filled, opaque, ti, depth + 1);
        }
        if (const Node* pn =
                ast_helpers::template_param_name_node(*params[i])) {
            bindings[pn->text] = filled.get();
        }
        tail.push_back(std::move(filled));
    }
    for (auto& t : tail) list.push_back(std::move(t));
    return true;
}

bool fill_short_arg_lists_rec(
    Node& n, const std::unordered_set<std::string_view>* opaque,
    const target::TargetInfo& ti, int depth) {
    bool changed = false;
    for (auto& c : n.children) {
        if (c && fill_short_arg_lists_rec(*c, opaque, ti, depth)) changed = true;
    }
    if (fill_short_arg_list(n, opaque, depth, ti)) changed = true;
    return changed;
}

// Cheap pre-test: is there any TemplateId written shorter than its
// primary's parameter list? Most args have none, and the leg runs for
// every arg whose direct match failed.
bool has_short_arg_list(const Node& n) {
    for (const auto& c : n.children) {
        if (c && has_short_arg_list(*c)) return true;
    }
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Declaration* prim = class_template_primary_of(*n.children[0]);
    if (!prim) return false;
    const Node& td = *prim->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const std::size_t n_complete =
        completable_param_count(td.children[0]->children);
    return n_complete != std::string::npos
           && n.children[1]->children.size() < n_complete;
}

// nullptr when no TemplateId in `arg` could be completed. `opaque`:
// see `fill_short_arg_list` (null for a requested ARGUMENT, the
// spec's type parameters for a PATTERN).
NodePtr fill_defaulted_args(
    const Node& arg, const target::TargetInfo& ti,
    const std::unordered_set<std::string_view>* opaque = nullptr) {
    if (!has_short_arg_list(arg)) return nullptr;
    NodePtr copy = deep_copy(arg);
    if (!copy) return nullptr;
    if (!fill_short_arg_lists_rec(*copy, opaque, ti)) return nullptr;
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

// c6f1p round 4 — the spec's pattern list with its NESTED short
// template-ids completed too. [temp.arg]/9 completes EVERY template-id
// from its template's defaults, not only the specialisation's own
// list: in `template<class A> struct CT<D<A>*>` over `template<class A,
// class B = int> struct D`, the pattern IS `D<A, int>*`. The top level
// is `completed_spec_args`; each argument is then completed at every
// depth by the SAME filler the requested-argument leg of
// `try_match_spec` uses (`fill_defaulted_args` → `fill_default_arg` /
// `template_param_default`), so the pattern side and the argument side
// are completed by one rule. Both consumers need it:
//  * ORDERING — `patterns_more_specialized` compares `D<A, B>` with
//    `D<A>` as two lists of different length and answers false both
//    ways, so once the argument leg let the generic spec match a
//    short argument too, the two specs tied and the PRIMARY was picked
//    silently (`CT<std::vector<T, A>>` + `CT<std::vector<T>>`);
//  * MATCHING — a short pattern against an argument written in FULL
//    (`CT<D<A>*>` vs `CT<D<char, int>*>`) missed on the arity alone.
// `storage` owns the completed copies; it stays empty (and the list is
// `completed_spec_args`'s own) when nothing nested was completable.
std::vector<const Node*> completed_spec_patterns(
        const Declaration& primary, const Declaration& spec,
        std::size_t limit, std::vector<NodePtr>& storage, const target::TargetInfo& ti) {
    std::vector<const Node*> args = completed_spec_args(primary, spec, limit);
    const std::unordered_set<std::string_view> opaque = spec_type_params(spec);
    for (const Node*& a : args) {
        if (!a || a->kind == NodeKind::PackExpansion) continue;
        if (NodePtr filled = fill_defaulted_args(*a, ti, &opaque)) {
            a = filled.get();
            storage.push_back(std::move(filled));
        }
    }
    return args;
}

bool any_dependent_node(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && any_dependent_node(*c)) return true;
    }
    return false;
}

// The patterns are ordered as TYPES, and an alias is the type it names
// ([dcl.typedef]/2): with `using us = dur<long, int>;` the pattern
// `X<us, T>` is more specialized than `X<dur<R, P>, T>`. Compared as
// written, a name absorbs nothing and is absorbed by nothing but a bare
// parameter, so the two tied and the PRIMARY was used silently. An alias
// whose target depends on a parameter is left as written: nothing here
// says what it stands for. A template-id's head is no argument.
void reduce_pattern_aliases(NodePtr& slot, SymbolTable& st) {
    for (int hop = 0; slot && hop < kArgReductionBackstop; ++hop) {
        NodePtr next;
        if (slot->kind == NodeKind::NameRef
            || slot->kind == NodeKind::QualifiedName) {
            const Declaration* d = slot->resolved_decl;
            if (!d && slot->kind == NodeKind::QualifiedName
                && !slot->children.empty() && slot->children.back()) {
                d = slot->children.back()->resolved_decl;
            }
            const Node* target = d && d->ast_node && !d->is_template
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (target && !any_dependent_node(*target)) {
                next = deep_copy(*target);
            } else if (slot->kind == NodeKind::QualifiedName
                       && !any_dependent_node(*slot)) {
                next = reduce_member_alias_for_key(*slot, st);
            }
        } else if (slot->kind == NodeKind::TemplateId
                   && !any_dependent_node(*slot)) {
            next = try_reduce_alias_template_id(*slot, st);
        }
        if (!next) break;
        slot = std::move(next);
    }
    if (!slot || slot->kind == NodeKind::QualifiedName) return;
    const std::size_t first = slot->kind == NodeKind::TemplateId ? 1 : 0;
    for (std::size_t i = first; i < slot->children.size(); ++i) {
        if (slot->children[i]) reduce_pattern_aliases(slot->children[i], st);
    }
}

// The ORDERING form of `completed_spec_patterns`. Ordering compares two
// PATTERNS with each other, and `patterns_more_specialized` tells a
// deducible parameter from any other name by SPELLING — so a nested
// default that merely spells one of the spec's parameter names (`struct
// T {}; template<class A, class B = T> struct D;` under `template<class
// T> struct CT<D<T>*>`) would be read as that parameter, which is why the
// matching form refuses such a completion. Here the refusal is not
// needed: the spec's parameters are first renamed, consistently in every
// spec, to names no source can spell (`\x01` + the name; the same map
// for every spec, so two specs relate exactly as their written patterns
// did — alpha-equivalence), and the completion then runs with nothing to
// capture. A refused completion would tie `D<T>` against `D<A, B>` on
// the length alone and pick the PRIMARY. `names` owns the renamed
// spellings, `tp_out` receives the renamed parameter set.
std::vector<const Node*> ordering_patterns(
        SymbolTable& st, const Declaration& primary, const Declaration& spec,
        std::size_t limit, std::vector<NodePtr>& storage,
        std::deque<std::string>& names,
        std::unordered_set<std::string_view>& tp_out, const target::TargetInfo& ti) {
    std::vector<const Node*> args = completed_spec_args(primary, spec, limit);
    std::unordered_map<std::string_view, std::string_view> renamed;
    for (std::string_view n : spec_type_params(spec)) {
        names.push_back(std::string("\x01") + std::string(n));
        renamed[n] = names.back();
        tp_out.insert(names.back());
    }
    std::function<void(Node&)> rename = [&](Node& n) {
        if ((n.kind == NodeKind::NameRef || n.kind == NodeKind::TemplateId)
            && !n.text.empty()) {
            auto it = renamed.find(n.text);
            if (it != renamed.end()) n.text = it->second;
        }
        for (auto& c : n.children) {
            if (c) rename(*c);
        }
    };
    for (const Node*& a : args) {
        if (!a) continue;
        NodePtr copy = deep_copy(*a);
        if (!copy) continue;  // a non-null node always copies
        rename(*copy);
        reduce_pattern_aliases(copy, st);
        if (copy->kind != NodeKind::PackExpansion) {
            fill_short_arg_lists_rec(*copy, nullptr, ti);
        }
        a = copy.get();
        storage.push_back(std::move(copy));
    }
    return args;
}

bool try_match_spec_list(SymbolTable& st,
                         const Declaration& spec,
                         const std::vector<const Node*>& args,
                         const std::vector<const Node*>& requested_args,
                         SpecMatch& out,
                         const Node* primary_params) {
    auto spec_tp = spec_type_params(spec);
    // c6-r2 (#1657) — the spec's template-template parameters, for the
    // ttp arm's [temp.arg.template]/3 fit check (deduce.h).
    const Node* spec_params = nullptr;
    if (spec.template_decl_node && !spec.template_decl_node->children.empty()
        && spec.template_decl_node->children[0]
        && spec.template_decl_node->children[0]->kind
               == NodeKind::TemplateParamList) {
        spec_params = spec.template_decl_node->children[0].get();
    }
    TtpParamListScope ttp_scope(spec_params, &st);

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
        // #2031 — an alias whose target is a `decltype` is answered in
        // the ALIAS's own scope, by the one authority (deduce.cpp
        // `infer_decltype_type`). The key's hook asks it scope-lessly,
        // which cannot look an overload set up (`using R =
        // decltype(g(5));` with `S1 g(int); S2 g(S2);` inside `main`);
        // the same question with the scope the operand was written in
        // ranks the set through the one overload ranker.
        std::function<bool(const Node&)> any_dependent =
            [&](const Node& t) -> bool {
            if (t.is_dependent) return true;
            for (const auto& c : t.children) {
                if (c && any_dependent(*c)) return true;
            }
            return false;
        };
        if (target->kind == NodeKind::DecltypeExpr && d->owning_scope
            && !any_dependent(*target)) {
            if (NodePtr ty = infer_decltype_type(*target, st,
                                                 d->owning_scope)) {
                if (!any_dependent(*ty)) {
                    const Node* raw = ty.get();
                    out.mapping_storage.push_back(std::move(ty));
                    return raw;
                }
            }
        }
        // `decltype(sizeof(X))` / `decltype(sizeof X)` produces the
        // `size_t` integer type — the target's `size_type` (T2, #2300:
        // `unsigned long` on LP64). Synthesise the BuiltinType so the
        // spec picker can match `numeric_limits<unsigned long>` against
        // `numeric_limits<size_t>` end-to-end.
        if (target->kind == NodeKind::DecltypeExpr
            && !target->children.empty()
            && target->children[0]
            && (target->children[0]->kind == NodeKind::SizeofExpr
                 || target->children[0]->kind == NodeKind::SizeofType)) {
            NodePtr syn = semantics::size_t_type_node(*target, st.target_info());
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
    // (otherwise unchanged) matcher on the reduced form, hop after
    // hop until the chain ends (`kArgReductionBackstop` above). The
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
    // #3119 — a member alias of a class-template SPECIALISATION
    // (`pointee<const int*>::type`, `id<int*>::type`) names the type its
    // instance's alias denotes ([dcl.typedef]/2, [temp.type]/1), but
    // the QualifiedName carries no pin for `peel_alias_once` to follow
    // (the member lives in the pattern the arguments select, not in a
    // declaration the resolver could stamp), and the key's hook reduces
    // only an alias naming a class template-id. So a pattern that
    // destructures its argument (`is_c<const T>`, `is_p<T*>`) saw an
    // unreduced name and the primary was taken silently, while a
    // whole-type pattern (`same<A, A>`) matched through the speller.
    // THE engine's chase (`canonical::peel_alias_target`, whose
    // QualifiedName leg reduces `Head::member` through the
    // specialisation the head names) answers it; the tree it returns is
    // the engine's, released at the pass boundary, so the match keeps a
    // copy. It refuses a target still carrying an unbound parameter.
    //
    // The match must never come from a GUESSED arm (#2171's
    // evaluate-first rule): a non-type argument the chase cannot read
    // as a value is taken by it as if it selected the primary
    // (`cond<fls(3), int, long>::type`, tests/unit/tree_interp/
    // trait_fold_type_arg_member_alias_nttp; `cond<kArr[0], const int,
    // long>::type` before #3106 folded a subscript). Two checks, both
    // required:
    // - an ALLOW-list over every template argument in the name: a type
    //   (its own template arguments checked the same way; `decltype(p)`
    //   is one), a literal, or
    //   an expression the constant folder evaluates exactly
    //   (`try_fold_constant`: `kArr[0]`, `N + 1`, a constexpr name).
    //   Anything else — a constexpr call, a member access the folder
    //   does not read — refuses the chase.
    // - the pick the chase makes was DECIDED: an argument that wanted a
    //   value and got none marks the walk (`undecided_alias_pick_count`,
    //   #2172), and such an answer is refused rather than trusted.
    const auto& fold_ti = st.target_info();
    auto names_a_type = [](const Node& n) -> bool {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
            && n.children.back()) {
            d = n.children.back()->resolved_decl;
        }
        if (!d) {
            // An unpinned `Head<args>::member` is the member-alias shape
            // this chase exists for; its value reading, if it is one, is
            // left to the decided-pick check.
            return n.kind == NodeKind::QualifiedName;
        }
        return d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias;
    };
    std::function<bool(const Node&)> args_have_values;
    auto arg_is_type_or_value = [&](const Node& c) -> bool {
        switch (c.kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::QualifiedType:
            case NodeKind::ArrayType:
            case NodeKind::FunctionType:
            case NodeKind::MemberPointerType:
            case NodeKind::TemplateId:
            case NodeKind::DecltypeExpr:
                return args_have_values(c);
            case NodeKind::IntegerLit:
            case NodeKind::BoolLit:
            case NodeKind::CharLit:
            case NodeKind::FloatLit:
            case NodeKind::NullPtrLit:
                return true;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                if (names_a_type(c)) return args_have_values(c);
                // An ENUMERATOR is a value too (`pu<UOne, const
                // int>::type`, `pe<E::One, T>::type`): the key's folder
                // keeps a namespace-scope one as written (#1040), so the
                // fold below refused it and the member alias was never
                // chased — `is_c<pe<E::One, const int>::type>` matched
                // no `is_c<const T>`. The pick itself reads its value
                // (`nttp_value`), and is still checked to be decided.
                const Declaration* d = c.resolved_decl;
                if (!d && c.kind == NodeKind::QualifiedName
                    && !c.children.empty() && c.children.back()) {
                    d = c.children.back()->resolved_decl;
                }
                if (d && d->kind == DeclKind::Enumerator) return true;
                break;
            }
            case NodeKind::UnaryOp: {
                // An ADDRESS constant (`pp<&gobj, const int>::type`)
                // is a value as well, compared as written by the pick;
                // the folder has no literal for it.
                const Node* o = c.punct_id == PunctuatorId::Amp
                        && c.children.size() == 1 ? c.children[0].get()
                                                  : nullptr;
                const Declaration* d = o ? o->resolved_decl : nullptr;
                if (o && !d && o->kind == NodeKind::QualifiedName
                    && !o->children.empty() && o->children.back()) {
                    d = o->children.back()->resolved_decl;
                }
                if (d && (d->kind == DeclKind::Variable
                          || d->kind == DeclKind::Function)) {
                    return true;
                }
                break;
            }
            default:
                break;
        }
        return semantics::try_fold_constant(c, fold_ti) != nullptr;
    };
    args_have_values = [&](const Node& n) -> bool {
        for (const auto& c : n.children) {
            if (!c) continue;
            if (n.kind == NodeKind::TemplateArgList) {
                if (!arg_is_type_or_value(*c)) return false;
            } else if (!args_have_values(*c)) {
                return false;
            }
        }
        return true;
    };
    auto peel_member_alias = [&](const Node& a) -> const Node* {
        if (a.kind != NodeKind::QualifiedName) return nullptr;
        if (!args_have_values(a)) return nullptr;
        const long undecided_before = undecided_alias_pick_count();
        const Node* t = canonical::peel_alias_target(a);
        if (undecided_alias_pick_count() != undecided_before) return nullptr;
        if (!t || t == &a) return nullptr;
        out.mapping_storage.push_back(deep_copy(*t));
        return out.mapping_storage.back().get();
    };
    // H3 root 1 — whether the last hop `reduce_arg_once` made was a TYPE
    // reduction (the hook, `decltype`, the alias peel) rather than a
    // value fold or the default strip; `match_at` keeps the end of the
    // type-reduction chain for the deep retry below.
    bool last_hop_typed = false;
    auto reduce_arg_once = [&](const Node& a) -> const Node* {
        last_hop_typed = true;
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
        if (const Node* t = peel_member_alias(a)) return t;
        last_hop_typed = false;
        // A non-type argument written as a constant EXPRESSION.
        // Routed through the pipeline's own evaluator — the very
        // function `fold_template_arg_constants` applies to this same
        // arg list, one pipeline pass LATER than the variable-template
        // fold that asks this matcher for its verdict (#899).
        // An argument already a literal is kept as written (the ONE
        // predicate `is_template_arg_literal`: a CharLit folded to an
        // int IntegerLit would bind a `char` parameter as `int`); a
        // SUFFIXED integer literal (`1u`, `type_modifiers != 0`) is
        // still reduced to its bare value for the match.
        //
        // w11-r2 - that reduction is done HERE, as a bare copy of the
        // value, not by re-folding: the folder types its result
        // (`make_int_lit` stamps `u` / `l`), so re-folding `0L` gave
        // `0L` again - a "reduction" that never changed the node. Each
        // failed match then hopped to `kArgReductionBackstop`, and a
        // recursive trait whose base case is a literal pattern
        // (`__static_gcd<A, 0>` over `intmax_t`) multiplied the hops
        // per level: std/chrono's `ratio` arithmetic never finished.
        if (a.kind == NodeKind::IntegerLit && a.type_modifiers != 0) {
            auto bare = std::make_unique<Node>();
            bare->kind = NodeKind::IntegerLit;
            bare->int_value = a.int_value;
            bare->start_loc = a.start_loc;
            bare->end_loc = a.end_loc;
            const Node* raw = bare.get();
            out.mapping_storage.push_back(std::move(bare));
            return raw;
        }
        const bool bare_literal = semantics::is_template_arg_literal(a);
        if (!bare_literal) {
            if (NodePtr folded = semantics::try_fold_constant(a, st.target_info())) {
                const Node* raw = folded.get();
                out.mapping_storage.push_back(std::move(folded));
                return raw;
            }
            // A concept-id argument is the bool it evaluates to
            // (`cond<!Addable<T>, Y, N>` substituted out of an alias
            // template matches `cond<false, T, F>` for T = int) — the
            // value `fold_template_arg_constants` gives the same
            // argument on the request path.
            if (NodePtr folded = semantics::fold_concept_id_argument(a, st)) {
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
        // c6f1p — and the reverse: complete an argument written short
        // from its template's defaults. See `fill_defaulted_args`.
        if (NodePtr filled = fill_defaulted_args(a, st.target_info())) {
            const Node* raw = filled.get();
            out.mapping_storage.push_back(std::move(filled));
            return raw;
        }
        return nullptr;
    };
    // #2058 — the PRIMARY's parameter at the position being matched
    // (set by the position loops below; null when unknown).
    const Node* cur_param = nullptr;
    // Set by `match_once` when the VALUE rule decided the position:
    // the reduction retries in `match_at` cannot change a value, and a
    // literal's reduction drops its TYPE (`0L` comes back as `0`).
    bool value_decided = false;
    auto param_at = [&](std::size_t j) -> const Node* {
        if (!primary_params || primary_params->children.empty()) {
            return nullptr;
        }
        const std::size_t n = primary_params->children.size();
        if (j < n) return primary_params->children[j].get();
        const Node* last = primary_params->children[n - 1].get();
        return (last && last->is_pack) ? last : nullptr;
    };
    auto match_once = [&](const Node& pattern, const Node& arg) -> bool {
        // #2058 — a non-type argument is a converted constant
        // expression of the PARAMETER's type ([temp.arg.nontype]/2),
        // and two of them are the same argument when they have the same
        // type and the same value ([temp.type]/1.3). For a parameter of
        // a fixed integral or enumeration type the conversion makes the
        // types equal, so the VALUES decide: for `template<int N>` the
        // argument `false` (what `narrow<double, double>::value` folds
        // to) IS `K<0>`, and for `template<E e>` `(E)4` IS `X<E::b>`.
        // For a placeholder parameter (`template<auto V>`) the TYPES
        // must agree as well — `Q<true>` is not `Q<1>`, `Q<'a'>` is not
        // `Q<97>`, `Ap<0L>` is not `Ap<0>`. Any other parameter (or an
        // argument whose type is not certain) keeps the structural
        // compare below.
        value_decided = false;
        // #3143 r2 — and a `T V` whose `T` the request binds to an
        // enumeration is one of that enumeration type (the key's rule,
        // `canonical::nttp_identity_bound`): `tk<E, E(2)>` takes the
        // explicit specialisation `tk<E, E::c>`.
        const std::size_t tj =
            canonical::nttp_param_type_index(cur_param, primary_params);
        const semantics::NttpIdentity ident =
            cur_param ? canonical::nttp_identity_bound(
                            semantics::nttp_identity_of_param(*cur_param),
                            canonical::nttp_type_binding(
                                *cur_param, tj < requested_args.size()
                                    ? requested_args[tj] : nullptr),
                            st.target_info())
                      : semantics::NttpIdentity::Structural;
        if (ident == semantics::NttpIdentity::Value) {
            if (const auto pv = canonical::enumeration_nttp_value(pattern, st.target_info())) {
                if (const auto av = canonical::enumeration_nttp_value(arg, st.target_info())) {
                    value_decided = true;
                    return *pv == *av;
                }
            }
        } else if (ident == semantics::NttpIdentity::TypedValue
                   && semantics::nttp_identity_of_argument(*cur_param, pattern)
                       == semantics::NttpIdentity::TypedValue
                   && semantics::nttp_identity_of_argument(*cur_param, arg)
                       == semantics::NttpIdentity::TypedValue) {
            const auto pt = semantics::nttp_literal_type(pattern, st.target_info());
            const auto at = semantics::nttp_literal_type(arg, st.target_info());
            if (pt && at) {
                value_decided = true;
                if (!(*pt == *at)) return false;
                const auto pv = semantics::nttp_value(pattern, st.target_info());
                const auto av = semantics::nttp_value(arg, st.target_info());
                if (pv && av) return *pv == *av;
                value_decided = false;
            }
        }
        if (spec_tp.empty()) {
            // Explicit spec — the SAME type ([temp.type]/1): literal
            // equality, one pinned declaration, or one canonical
            // identity (H3 root 1 — `same_canonical_type`, the one
            // predicate for "two spellings, one type": `S<const AI*>`
            // is `S<const int*>` with `using AI = int;`).
            if (types_equal_with_identity(pattern, arg, st.target_info())) return true;
            if (same_decl(pattern, arg)) return true;
            return same_canonical_type(pattern, arg, st.target_info());
        }
        // wave d20 F13 — a NON-dependent qualified pattern
        // (`X<T, V<int>::iterator>`, `X<T, V<int>::it>`) names ONE type:
        // nothing in it is deduced, so the argument must BE that type
        // ([temp.spec.partial.match]/2). `deduce_pattern` accepts an
        // unpinned QualifiedName as a non-deduced WILDCARD (CB-55 — the
        // call leg's rank step checks the type later; the #351 strict
        // exception needs a pin, which the member of an INSTANCE head
        // does not carry), so the specialisation matched `X<int, S>`
        // and `X<int, double>` alike. Decided here, where the symbol
        // table is — but ONE-SIDED: this only ever proves a MISMATCH.
        // Whenever it cannot (a side it cannot resolve, a qualifier it
        // cannot key), the old answer below stands.
        if (pattern.kind == NodeKind::QualifiedName
            && !mentions_any_name(pattern, spec_tp)) {
            const Scope* sc = spec.owning_scope;
            const InstanceRegistry* reg = st.instance_registry();
            auto top_named = [&](const Node* n) -> const Node* {
                for (int hop = 0; n && hop < 8; ++hop) {
                    if (n->kind != NodeKind::NameRef
                        && n->kind != NodeKind::QualifiedName
                        && n->kind != NodeKind::TemplateId) {
                        return n;
                    }
                    const Node* t = peel_type_alias_chain(n, st, sc, reg);
                    if (!t || t == n) return n;
                    n = t;
                }
                return nullptr;
            };
            auto named = [](const Node* n) {
                return n && (n->kind == NodeKind::NameRef
                             || n->kind == NodeKind::QualifiedName
                             || n->kind == NodeKind::TemplateId);
            };
            // The key of the class-template-id a `H::m` names its member
            // of — `H` read through its aliases (`using VI = V<int>;
            // VI::it`); empty when there is none or it cannot be keyed.
            auto instance_head_key = [&](const Node& n) -> std::string {
                std::string k;
                if (n.kind != NodeKind::QualifiedName || n.children.size() != 2
                    || !n.children[0]) {
                    return k;
                }
                const Node* h = n.children[0].get();
                if (h->kind != NodeKind::TemplateId) h = top_named(h);
                if (!h || h->kind != NodeKind::TemplateId) return k;
                if (!canonical::spell(*h,
                                      canonical::registry_key(st.target_info()),
                                      k, canonical::Pos::Arg)
                    || k.find("<expr>") != std::string::npos) {
                    k.clear();
                }
                return k;
            };
            // A plain class: not a template, not an instance of one.
            auto plain_class = [](const Declaration* d) {
                return d && d->kind == DeclKind::Type && !d->is_template
                       && !d->specialization_of && d->ast_node
                       && d->ast_node->kind == NodeKind::ClassDecl;
            };
            auto namespace_scope = [](const Declaration* d) {
                return d && d->owning_scope
                       && (d->owning_scope->kind == ScopeKind::Namespace
                           || d->owning_scope->kind == ScopeKind::Global);
            };
            const Node* pt = top_named(&pattern);
            const Declaration* pc =
                named(pt) ? class_declaration_of_type(pattern, st, sc, reg)
                          : nullptr;
            // Whether the pattern provably names a CLASS even before its
            // instance has a scope: its last hop is a name pinned to a
            // class declaration (`iterator` -> the member `it`), or a
            // template-id of a class template (`iterator` -> `TreeIt<K>`).
            bool pattern_is_class = pc != nullptr;
            bool pattern_is_member_class = false;
            // #3268 — the class the pattern's last hop is pinned to.
            const Declaration* pattern_pin_class = nullptr;
            if (!pattern_is_class && pt) {
                const Node* pin_node = pt;
                if (pt->kind == NodeKind::QualifiedName && !pt->children.empty())
                    pin_node = pt->children.back().get();
                if (pt->kind == NodeKind::TemplateId && !pt->children.empty())
                    pin_node = pt->children[0].get();
                const Declaration* pd = pin_node ? pin_node->resolved_decl
                                                 : nullptr;
                if (pd && pd->kind == DeclKind::Type && pd->ast_node
                    && pd->ast_node->kind == NodeKind::ClassDecl) {
                    pattern_is_class = true;
                    pattern_pin_class = pd;
                    pattern_is_member_class =
                        pt->kind != NodeKind::TemplateId && pd->owning_scope
                        && pd->owning_scope->kind == ScopeKind::Class;
                }
            }
            if (pattern_is_class) {
                const Node* at = top_named(&arg);
                if (at && !named(at)) {
                    // A class is not a builtin, a pointer, a reference,
                    // a cv-qualified type, an array or a function.
                    if (at->kind != NodeKind::DecltypeExpr
                        && at->kind != NodeKind::PackExpansion
                        && !at->is_dependent) {
                        return false;
                    }
                } else if (at) {
                    const Declaration* ac =
                        class_declaration_of_type(arg, st, sc, reg);
                    // A member of a class template's PRIMARY stands for
                    // every instance's: not a proof either way.
                    auto primary_member = [](const Declaration* d) {
                        for (const Scope* o = d ? d->owning_scope : nullptr;
                             o; o = o->parent) {
                            if (o->kind == ScopeKind::TemplateParams)
                                return true;
                            if (o->owning_decl && o->owning_decl->is_template)
                                return true;
                        }
                        return false;
                    };
                    if (pc && ac && ac != pc
                        && !(ac->ast_node && ac->ast_node == pc->ast_node)
                        && !primary_member(ac) && !primary_member(pc)) {
                        return false;   // two different classes
                    }
                    // #3268 — nor an enumeration ([basic.compound]).
                    if (g_member_alias_proofs_on && at->kind == NodeKind::NameRef
                        && at->resolved_decl && at->resolved_decl->ast_node
                        && at->resolved_decl->ast_node->kind
                               == NodeKind::EnumDecl) {
                        return member_alias_proof_cut();
                    }
                    // #3268 — the pattern's hops end on a name pinned
                    // to a plain namespace-scope class (`V<int>::it`
                    // with `using it = S;`, read through the instance
                    // once it exists — before its scope is complete,
                    // `class_declaration_of_type` has no answer yet):
                    // that pin is the class, and another plain
                    // namespace-scope class is another type.
                    if (g_member_alias_proofs_on && !pc && pattern_pin_class
                        && plain_class(pattern_pin_class)
                        && namespace_scope(pattern_pin_class)
                        && plain_class(ac) && namespace_scope(ac)
                        && ac != pattern_pin_class
                        && !(ac->ast_node
                             && ac->ast_node == pattern_pin_class->ast_node)) {
                        return member_alias_proof_cut();   // two different classes
                    }
                    if (!pc && pattern_is_member_class && plain_class(ac)
                        && namespace_scope(ac)) {
                        return false;   // a member class is not `::S`
                    }
                    if (!pc && pt && pt->kind == NodeKind::TemplateId
                        && plain_class(ac)) {
                        return false;   // a specialisation is not `S`
                    }
                    // Same class declaration — the PRIMARY's member, for
                    // every instance (`V<long>::it` is not `V<int>::it`):
                    // two known instance keys that differ.
                    const std::string hp = instance_head_key(pattern);
                    std::string ha = instance_head_key(arg);
                    if (ha.empty() && at != &arg) ha = instance_head_key(*at);
                    if (!hp.empty() && !ha.empty() && hp != ha) return false;
                }
            } else if (g_member_alias_proofs_on && pattern.children.size() >= 2
                       && pattern.children.back()
                       && pattern.children.back()->kind == NodeKind::NameRef) {
                // #3268 — a member ALIAS of an instance (`X<T,
                // V<int>::it>` with `using it = S;`, `Y<T, V<int>::
                // size_type>` with `using size_type = unsigned long;`)
                // names the type it reduces to — `reduce_inferred_alias_
                // ids`, the never-guessing reduction of an inferred type
                // (through `reduce_member_alias_for_key`, which commits
                // only on a FULLY reduced shape). Still
                // ONE-SIDED, and only where that reduction ENDS on a
                // type compared without any further reading: a builtin,
                // a name pinned to a plain namespace-scope class or
                // enumeration, a pointer or reference (only against a
                // builtin, a class or an enumeration). A reduction that
                // declines, or ends anywhere else (a template-id such as
                // std::map's `iterator = TreeIt<K>`, a cv-qualified type,
                // a member of an instance), proves nothing and the old
                // answer stands.
                // A reduction that read a member from a primary only
                // because a specialisation could not be decided yet
                // (#2172, `undecided_alias_pick_count`) is no proof.
                //
                // The reduction's result is then SETTLED: read
                // through namespace-scope aliases and a `decltype` the
                // key's hook reduces (`size_type = std::size_t` ->
                // `decltype(sizeof(0))` -> `unsigned long`), and so is
                // the argument. Before, a member alias reaching a
                // builtin through such a chain stayed a name, proved
                // nothing, and its specialisation kept matching every
                // argument.
                std::vector<NodePtr> settle_storage;
                auto settle = [&](const Node* n) -> const Node* {
                    for (int hop = 0; n && hop < 8; ++hop) {
                        if (n->kind == NodeKind::DecltypeExpr) {
                            NodePtr r = alias_reduce_hook(st)(*n);
                            if (!r) return n;
                            settle_storage.push_back(std::move(r));
                            n = settle_storage.back().get();
                            continue;
                        }
                        if (n->kind != NodeKind::NameRef
                            && n->kind != NodeKind::QualifiedName) {
                            return n;
                        }
                        const Declaration* d =
                            n->kind == NodeKind::NameRef
                                ? n->resolved_decl
                                : (n->resolved_decl
                                       ? n->resolved_decl
                                       : (n->children.empty()
                                              || !n->children.back()
                                              ? nullptr
                                              : n->children.back()
                                                    ->resolved_decl));
                        if (!d || !d->ast_node || !namespace_scope(d)
                            || (d->ast_node->kind != NodeKind::UsingAliasDecl
                                && d->ast_node->kind
                                       != NodeKind::TypedefDecl)) {
                            return n;
                        }
                        const Node* t = peel_type_alias_chain(n, st, sc, reg);
                        if (!t || t == n) return n;
                        n = t;
                    }
                    return n;
                };
                auto any_dependent = [](const Node* n) {
                    std::function<bool(const Node&)> dep =
                        [&](const Node& x) -> bool {
                        if (x.is_dependent) return true;
                        for (const auto& c : x.children) {
                            if (c && dep(*c)) return true;
                        }
                        return false;
                    };
                    return !n || dep(*n);
                };
                const long undecided_before = undecided_alias_pick_count();
                NodePtr red = reduce_member_alias_for_key(pattern, st);
                if (!red) {
                    red = deep_copy(pattern);
                    reduce_inferred_alias_ids(red, st);
                }
                const Node* rt = red ? settle(red.get()) : nullptr;
                if (rt && (any_dependent(rt)
                           || undecided_alias_pick_count() != undecided_before)) {
                    rt = nullptr;
                }
                const Node* at = settle(top_named(&arg));
                auto builtin = [](const Node* n) {
                    return n && n->kind == NodeKind::BuiltinType
                           && n->children.empty();
                };
                auto compound = [](const Node* n) {
                    return n && (n->kind == NodeKind::PointerType
                                 || n->kind == NodeKind::ReferenceType)
                           && !n->is_dependent;
                };
                auto plain_ns_class = [&](const Node* n) -> const Declaration* {
                    if (!n || n->kind != NodeKind::NameRef) return nullptr;
                    const Declaration* d = n->resolved_decl;
                    return plain_class(d) && namespace_scope(d) ? d : nullptr;
                };
                // A namespace-scope enumeration, pinned.
                auto ns_enum = [&](const Node* n) -> const Declaration* {
                    if (!n || n->kind != NodeKind::NameRef) return nullptr;
                    const Declaration* d = n->resolved_decl;
                    return d && d->ast_node
                                   && d->ast_node->kind == NodeKind::EnumDecl
                                   && namespace_scope(d)
                               ? d
                               : nullptr;
                };
                auto arg_class = [&]() -> const Declaration* {
                    if (!at || !named(at)) return nullptr;
                    const Declaration* d =
                        class_declaration_of_type(arg, st, sc, reg);
                    return plain_class(d) && namespace_scope(d) ? d : nullptr;
                };
                if (builtin(rt) && at) {
                    if (builtin(at)) {
                        std::string ps, as;
                        if (canonical::spell(*rt,
                                             canonical::registry_key(
                                                 st.target_info()),
                                             ps, canonical::Pos::Arg)
                            && canonical::spell(*at,
                                                canonical::registry_key(
                                                    st.target_info()),
                                                as, canonical::Pos::Arg)
                            && !ps.empty() && !as.empty() && ps != as) {
                            return member_alias_proof_cut();   // two different builtins
                        }
                    } else if (compound(at) || arg_class() || ns_enum(at)) {
                        return member_alias_proof_cut();   // a builtin is no class or pointer
                    }
                } else if (const Declaration* rc = plain_ns_class(rt)) {
                    if (at && (builtin(at) || compound(at) || ns_enum(at))) {
                        return member_alias_proof_cut();   // a class is no builtin or pointer
                    }
                    const Declaration* ac = arg_class();
                    if (ac && ac != rc
                        && !(ac->ast_node && ac->ast_node == rc->ast_node)) {
                        return member_alias_proof_cut();   // two different classes
                    }
                } else if (const Declaration* re = ns_enum(rt)) {
                    const Declaration* ae = ns_enum(at);
                    if (at && (builtin(at) || compound(at) || arg_class()
                               || (ae && ae != re))) {
                        return member_alias_proof_cut();   // an enumeration is its own type
                    }
                } else if (compound(rt) && at
                           && (builtin(at) || arg_class() || ns_enum(at))) {
                    return member_alias_proof_cut();   // a pointer is no builtin or class
                }
            }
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
                                   out.mapping_storage, st.target_info(),
                                   /*strict_partial_spec=*/true,
                                   &out.spec_pack_mapping)) {
            return true;
        }
        out.spec_mapping = std::move(saved_map);
        out.spec_pack_mapping = std::move(saved_pack);
        return false;
    };
    // H3 root 1 (#1614 #2152) — the reduction `reduce_arg_once` applies
    // reaches only the TOP of an argument, but an alias is the type it
    // names at EVERY position ([dcl.typedef]/2): `tr<BIP>` with `using
    // BI = Box<int>; using BIP = BI*;` peels to `BI*` and then compared
    // `Box<T>*` against a pointer to the NAME `BI` — deduction is
    // structural and saw a NameRef where the pattern has a template-id,
    // so `tr<Box<T>*>` missed (`Tag<BI>` against `Tag<Box<T>>`, `const
    // BI` against `const Box<T>`, `BI&` against `Box<T>&` alike). The
    // registry KEY spells all of these as the type they name; this
    // rebuilds the argument the same way for the match: the type
    // reductions of `reduce_arg_once` (the key's `alias_reduce_hook`,
    // `decltype` of an id-expression, the alias peel — never the value
    // fold or the default strip / fill, which are argument-LIST moves)
    // applied at the top and then inside every type wrapper and every
    // template-argument position. Null when nothing changed. A
    // reduction that would introduce a DEPENDENT node into a
    // non-dependent argument (an alias of an uninstantiated primary's
    // body) is refused — it would bind a spec parameter to the
    // primary's own `T`.
    auto reduce_type_once = [&](const Node& a) -> const Node* {
        if (a.kind == NodeKind::BuiltinType || type_names_class_directly(a)) {
            return nullptr;
        }
        if (NodePtr t = alias_reduce_hook(st)(a)) {
            const Node* raw = t.get();
            out.mapping_storage.push_back(std::move(t));
            return raw;
        }
        if (const Node* t = decltype_declared_type(a)) return t;
        if (const Node* t = peel_alias_once(a)) return t;
        return peel_member_alias(a);
    };
    std::function<NodePtr(const Node&, int)> reduce_deep =
        [&](const Node& a, int depth) -> NodePtr {
        if (depth > kArgReductionBackstop) {
            note_arg_reduction_cut("reduce_deep");
            return nullptr;
        }
        const Node* cur = &a;
        for (int hop = 0;; ++hop) {
            const Node* r = reduce_type_once(*cur);
            if (!r || r == cur) break;
            if (hop == kArgReductionBackstop) {
                note_arg_reduction_cut("reduce_deep");
                break;
            }
            cur = r;
        }
        // Positions that hold a TYPE (or a template argument): the
        // wrappers' operands and a template-id's argument list.
        std::vector<std::size_t> slots;
        switch (cur->kind) {
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::QualifiedType:
            case NodeKind::ArrayType:
                if (!cur->children.empty()) slots.push_back(0);
                break;
            case NodeKind::MemberPointerType:
                for (std::size_t i = 0; i < cur->children.size() && i < 2;
                     ++i) {
                    slots.push_back(i);
                }
                break;
            default:
                break;
        }
        std::vector<NodePtr> repl(cur->children.size());
        bool changed = cur != &a;
        for (std::size_t i : slots) {
            if (cur->children[i]) {
                repl[i] = reduce_deep(*cur->children[i], depth + 1);
                if (repl[i]) changed = true;
            }
        }
        std::vector<NodePtr> arg_repl;
        const Node* arg_list = nullptr;
        if (cur->kind == NodeKind::TemplateId && cur->children.size() >= 2
            && cur->children[1]
            && cur->children[1]->kind == NodeKind::TemplateArgList) {
            arg_list = cur->children[1].get();
            arg_repl.resize(arg_list->children.size());
            for (std::size_t i = 0; i < arg_list->children.size(); ++i) {
                const Node* c = arg_list->children[i].get();
                if (!c) continue;
                arg_repl[i] = reduce_deep(*c, depth + 1);
                if (arg_repl[i]) changed = true;
            }
        }
        if (!changed) return nullptr;
        NodePtr copy = deep_copy(*cur);
        for (std::size_t i : slots) {
            if (repl[i]) copy->children[i] = std::move(repl[i]);
        }
        if (arg_list) {
            Node& al = *copy->children[1];
            for (std::size_t i = 0; i < arg_repl.size(); ++i) {
                if (arg_repl[i]) al.children[i] = std::move(arg_repl[i]);
            }
        }
        return copy;
    };
    // `reduce_deep` GUIDED by the pattern: the argument is reduced only
    // where the pattern needs a shape there — under a wrapper or a
    // template-id the pattern spells — and kept as written where the
    // pattern binds a spec parameter (`Box<T>` against `Box<size_t>`
    // binds `T` to `size_t`; identity is asked of the binding later,
    // through `same_canonical_type`). A position where the reduced
    // argument cannot have the pattern's shape (another wrapper kind,
    // another class template) sets `hopeless`: no rebuild can match,
    // and none is made — the match is retried on the deep form only
    // when it might succeed, so a failing spec costs no copies (in
    // std, nearly every pattern a request is tried against fails).
    auto structural_kind = [](NodeKind k) {
        return k == NodeKind::TemplateId || k == NodeKind::PointerType
               || k == NodeKind::ReferenceType
               || k == NodeKind::QualifiedType || k == NodeKind::ArrayType
               || k == NodeKind::MemberPointerType;
    };
    auto class_head_decl = [](const Node& tid) -> const Declaration* {
        if (tid.kind != NodeKind::TemplateId || tid.children.empty()
            || !tid.children[0]) {
            return nullptr;
        }
        const Node& h = *tid.children[0];
        const Declaration* d = h.resolved_decl;
        if (!d && h.kind == NodeKind::QualifiedName && !h.children.empty()
            && h.children.back()) {
            d = h.children.back()->resolved_decl;
        }
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
        return d;
    };
    // The CHEAP half, asked first: can a reduction change anything the
    // pattern looks at? A plain walk of both trees, no reduction and no
    // copy: true only where the pattern has a shape (or a concrete
    // leaf) and the argument holds a name some reduction may rewrite —
    // an alias, a member typedef, an alias-template-id, a `decltype` —
    // not a class, a builtin or a wrapper the pattern cannot have.
    auto reducible_name = [](const Node& n) -> bool {
        switch (n.kind) {
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
                return !type_names_class_directly(n);
            case NodeKind::DecltypeExpr:
                return true;
            default:
                return false;
        }
    };
    std::function<bool(const Node&)> holds_reducible_name =
        [&](const Node& n) -> bool {
        if (reducible_name(n)) return true;
        for (const auto& c : n.children) {
            if (c && holds_reducible_name(*c)) return true;
        }
        return false;
    };
    std::function<bool(const Node&, const Node&, int)> deep_may_help =
        [&](const Node& pat, const Node& a, int depth) -> bool {
        if (depth > kArgReductionBackstop) return false;
        if (pat.kind == NodeKind::NameRef && pat.is_dependent) return false;
        if (!structural_kind(pat.kind)) return holds_reducible_name(a);
        if (reducible_name(a)) return true;
        if (a.kind != pat.kind) return false;
        if (a.kind == NodeKind::TemplateId) {
            const Declaration* hp = class_head_decl(pat);
            const Declaration* ha = class_head_decl(a);
            if (hp && ha && hp != ha && hp->ast_node != ha->ast_node) {
                return false;
            }
            if (a.children.size() < 2 || pat.children.size() < 2
                || !a.children[1] || !pat.children[1]) {
                return false;
            }
            const Node& al = *a.children[1];
            const Node& pl = *pat.children[1];
            if (al.children.size() != pl.children.size()) {
                return holds_reducible_name(al);
            }
            for (std::size_t i = 0; i < al.children.size(); ++i) {
                if (al.children[i] && pl.children[i]
                    && deep_may_help(*pl.children[i], *al.children[i],
                                     depth + 1)) {
                    return true;
                }
            }
            return false;
        }
        const std::size_t n =
            a.kind == NodeKind::MemberPointerType ? 2 : 1;
        for (std::size_t i = 0;
             i < n && i < a.children.size() && i < pat.children.size(); ++i) {
            if (a.children[i] && pat.children[i]
                && deep_may_help(*pat.children[i], *a.children[i],
                                 depth + 1)) {
                return true;
            }
        }
        return false;
    };
    std::function<NodePtr(const Node&, const Node&, int, bool&, bool)>
        reduce_guided = [&](const Node& pat, const Node& a, int depth,
                            bool& hopeless, bool top_done) -> NodePtr {
        if (depth > kArgReductionBackstop) {
            note_arg_reduction_cut("reduce_deep");
            return nullptr;
        }
        // A spec parameter binds whatever is written.
        if (pat.kind == NodeKind::NameRef && pat.is_dependent) return nullptr;
        // A concrete leaf of the pattern: the argument's whole type.
        if (!structural_kind(pat.kind)) return reduce_deep(a, depth);
        const Node* cur = &a;
        for (int hop = 0; !top_done; ++hop) {
            const Node* r = reduce_type_once(*cur);
            if (!r || r == cur) break;
            if (hop == kArgReductionBackstop) {
                note_arg_reduction_cut("reduce_deep");
                break;
            }
            cur = r;
        }
        if (cur->kind != pat.kind) {
            hopeless = true;
            return nullptr;
        }
        // Pairs of (pattern child, argument child) the shape lines up.
        std::vector<std::pair<const Node*, std::size_t>> slots;
        const Node* pat_args = nullptr;
        const Node* cur_args = nullptr;
        switch (cur->kind) {
            case NodeKind::QualifiedType:
            case NodeKind::ReferenceType:
                // A different cv keyword / reference form is matched (or
                // not) by the deducer itself — the unguided rebuild.
                if (cur->keyword_id != pat.keyword_id
                    || cur->punct_id != pat.punct_id) {
                    return reduce_deep(a, depth);
                }
                [[fallthrough]];
            case NodeKind::PointerType:
            case NodeKind::ArrayType:
                if (!cur->children.empty() && !pat.children.empty()
                    && cur->children[0] && pat.children[0]) {
                    slots.emplace_back(pat.children[0].get(), 0);
                }
                break;
            case NodeKind::MemberPointerType:
                for (std::size_t i = 0; i < 2 && i < cur->children.size()
                                        && i < pat.children.size();
                     ++i) {
                    if (cur->children[i] && pat.children[i]) {
                        slots.emplace_back(pat.children[i].get(), i);
                    }
                }
                break;
            case NodeKind::TemplateId: {
                const Declaration* hp = class_head_decl(pat);
                const Declaration* ha = class_head_decl(*cur);
                if (hp && ha && hp != ha && hp->ast_node != ha->ast_node) {
                    hopeless = true;
                    return nullptr;
                }
                if (cur->children.size() >= 2 && pat.children.size() >= 2
                    && cur->children[1] && pat.children[1]
                    && cur->children[1]->kind == NodeKind::TemplateArgList
                    && pat.children[1]->kind == NodeKind::TemplateArgList) {
                    cur_args = cur->children[1].get();
                    pat_args = pat.children[1].get();
                    if (cur_args->children.size()
                        != pat_args->children.size()) {
                        return reduce_deep(a, depth);
                    }
                }
                break;
            }
            default:
                break;
        }
        bool changed = cur != &a;
        std::vector<NodePtr> repl(cur->children.size());
        for (const auto& [pc, i] : slots) {
            repl[i] = reduce_guided(*pc, *cur->children[i], depth + 1,
                                    hopeless, false);
            if (hopeless) return nullptr;
            if (repl[i]) changed = true;
        }
        std::vector<NodePtr> arg_repl;
        if (cur_args) {
            arg_repl.resize(cur_args->children.size());
            for (std::size_t i = 0; i < cur_args->children.size(); ++i) {
                const Node* c = cur_args->children[i].get();
                const Node* pc = pat_args->children[i].get();
                if (!c || !pc) continue;
                arg_repl[i] = reduce_guided(*pc, *c, depth + 1, hopeless,
                                            false);
                if (hopeless) return nullptr;
                if (arg_repl[i]) changed = true;
            }
        }
        if (!changed) return nullptr;
        NodePtr copy = deep_copy(*cur);
        for (std::size_t i = 0; i < repl.size(); ++i) {
            if (repl[i]) copy->children[i] = std::move(repl[i]);
        }
        if (cur_args) {
            Node& al = *copy->children[1];
            for (std::size_t i = 0; i < arg_repl.size(); ++i) {
                if (arg_repl[i]) al.children[i] = std::move(arg_repl[i]);
            }
        }
        return copy;
    };
    // #3144 — `const CU<long>` with `template<class U> using CU = const
    // U;` is `const long`: the cv the alias template adds MERGES with
    // the cv written over it ([dcl.type.cv]/1, [temp.alias]/2). Matched
    // as written, `RC<const T>` peeled the outer `const` and deduced
    // T = `CU<long>` (= `const long`). Under a cv pattern, an argument
    // whose cv chain ends in an alias-template id that reduces to a
    // cv-qualified type is matched in its reduced form, where the
    // deducer's cv strip sees the whole set; any other argument is
    // matched as before.
    auto merge_alias_template_cv = [&](const Node& pattern,
                                       const Node& arg) -> NodePtr {
        if (pattern.kind != NodeKind::QualifiedType
            || arg.kind != NodeKind::QualifiedType) {
            return nullptr;
        }
        const Node* core = &arg;
        while (core && core->kind == NodeKind::QualifiedType
               && core->children.size() == 1 && core->children[0]) {
            core = core->children[0].get();
        }
        if (!core || core->kind != NodeKind::TemplateId) return nullptr;
        NodePtr reduced = try_reduce_alias_template_id(*core, st);
        if (!reduced || reduced->kind != NodeKind::QualifiedType) {
            return nullptr;
        }
        NodePtr copy = deep_copy(arg);
        Node* slot = copy.get();
        while (slot->children[0]->kind == NodeKind::QualifiedType) {
            slot = slot->children[0].get();
        }
        slot->children[0] = std::move(reduced);
        return copy;
    };
    auto match_at = [&](const Node& pattern, const Node& arg) -> bool {
        if (NodePtr merged = merge_alias_template_cv(pattern, arg)) {
            const Node* raw = merged.get();
            out.mapping_storage.push_back(std::move(merged));
            if (match_once(pattern, *raw)) return true;
        }
        if (match_once(pattern, arg)) return true;
        if (value_decided) return false;   // #2058 — see `value_decided`
        if (g_dbg_spec) {
            std::fprintf(stderr, "spec-match: direct miss pattern kind=%d arg kind=%d\n",
                         (int)pattern.kind, (int)arg.kind);
        }
        const Node* cur = &arg;
        // The end of the TYPE-reduction chain from `arg` (and whether the
        // chain ended there because nothing reduces any more).
        const Node* type_top = &arg;
        bool type_top_final = false;
        bool typed_chain = true;
        for (int depth = 0;; ++depth) {
            const Node* reduced = reduce_arg_once(*cur);
            // The TYPE reductions of the chain's typed end were all tried
            // here and none moved it (this hop was a value fold / default
            // strip, or nothing reduced): the guided rebuild must not ask
            // them again — that re-ask was the expensive half of a
            // rebuild that then found the shape impossible.
            if (cur == type_top
                && (!reduced || reduced == cur || !last_hop_typed)) {
                type_top_final = true;
            }
            if (!reduced || reduced == cur) {
                if (typed_chain) type_top_final = true;
                break;
            }
            if (depth == kArgReductionBackstop) {
                note_arg_reduction_cut("match_at");
                break;
            }
            cur = reduced;
            if (typed_chain && last_hop_typed) {
                type_top = cur;
            } else {
                typed_chain = false;
            }
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: hop %d kind=%d '%s'\n",
                             depth, (int)cur->kind,
                             std::string(cur->text).c_str());
            }
            if (match_once(pattern, *cur)) return true;
        }
        // H3 root 1 — the argument reduced at EVERY position (see
        // `reduce_deep`), tried once, after every top-level retry —
        // and only against a STRUCTURAL pattern: a bare name (a spec
        // parameter, or a concrete type an explicit spec spells) is
        // answered by identity (`same_canonical_type`) at any depth of
        // the argument already, so the rebuild could not change it.
        const bool structural_pattern =
            pattern.kind == NodeKind::TemplateId
            || pattern.kind == NodeKind::PointerType
            || pattern.kind == NodeKind::ReferenceType
            || pattern.kind == NodeKind::QualifiedType
            || pattern.kind == NodeKind::ArrayType
            || pattern.kind == NodeKind::MemberPointerType;
        bool hopeless = false;
        if (structural_pattern && deep_may_help(pattern, *type_top, 0)) {
            // The top was reduced (and tried) by the loop above; when its
            // chain ran to the end there, only the positions INSIDE are
            // new, and a rebuild that changes none of them is no retry.
            NodePtr deep = reduce_guided(pattern, *type_top, 0, hopeless,
                                         type_top_final);
            if (deep && !hopeless) {
                if (any_dependent_node(arg) || !any_dependent_node(*deep)) {
                    const Node* raw = deep.get();
                    out.mapping_storage.push_back(std::move(deep));
                    if (g_dbg_spec) {
                        std::fprintf(stderr, "spec-match: deep-reduced "
                                     "arg kind=%d\n", (int)raw->kind);
                    }
                    if (match_once(pattern, *raw)) return true;
                }
            }
        }
        // c6f1p3 — a parameter deduced from TWO positions (`X<R, R>`)
        // must get the same TYPE from both ([temp.deduct.type]/2), not
        // the same spelling: the first position binds `R` to the arg as
        // written (`i64`, `Clk::rep`), and the second arrived as `long
        // long` — the retry above reduces only the NEW arg, never the
        // one already bound, so `CR<i64, long long>` missed `CR<R, R>`
        // (and `common_type<int64_t, long long>` fell to the generic
        // `common_type<T, U>`). Compare both through the same alias
        // peel the retry uses.
        if (!spec_tp.empty() && pattern.kind == NodeKind::NameRef) {
            auto it = out.spec_mapping.find(pattern.text);
            if (it != out.spec_mapping.end() && it->second) {
                // #2031 — the SAME reduction the retry above applies
                // (`reduce_arg_once`: the key's `alias_reduce_hook`,
                // then the one-hop legs), not the alias peel alone: a
                // first position bound to `R` with `using R =
                // decltype(g(5));` is a `decltype` one hop down, and
                // `same<R, S1>` missed `same<A, A>` while `same<S1, R>`
                // (the reduction on the NEW arg) matched.
                auto peel_all = [&](const Node* n) -> const Node* {
                    for (int hop = 0; hop < 8 && n; ++hop) {
                        const Node* t = reduce_arg_once(*n);
                        if (!t || t == n) break;
                        n = t;
                    }
                    return n;
                };
                const Node* bound = peel_all(it->second);
                const Node* given = peel_all(&arg);
                if (bound && given && types_equal_with_identity(*bound, *given, st.target_info())) {
                    return true;
                }
            }
        }
        // #3267 — the PATTERN is a type too: a non-dependent one
        // spelled through an alias (`X<T, N>` with `using N =
        // decltype(nullptr);`) names the type it reduces to
        // ([dcl.typedef]/2, [dcl.type.decltype]), exactly as the
        // argument does. Every retry above reduces only the argument,
        // which reaches the builtin `std::nullptr_t` while the pattern
        // stayed `decltype(nullptr)` — so `X<int, N>` and even
        // `X<int, decltype(nullptr)>` missed the specialisation. Reduce
        // the pattern by the same `reduce_arg_once` and retry against
        // the argument and its reduced end. A pattern naming any of
        // the specialisation's parameters is never reduced (that is
        // deduction's job), and a retry can only turn a miss into a
        // MATCH of two spellings of one type.
        if (!mentions_any_name(pattern, spec_tp)
            && (pattern.kind == NodeKind::NameRef
                || pattern.kind == NodeKind::DecltypeExpr)) {
            const Node* pcur = &pattern;
            for (int hop = 0; hop < 8; ++hop) {
                const Node* pr = reduce_arg_once(*pcur);
                if (!pr || pr == pcur || !last_hop_typed) break;
                pcur = pr;
                if (match_once(*pcur, arg)) return true;
                if (type_top != &arg && match_once(*pcur, *type_top)) {
                    return true;
                }
            }
        }
        return false;
    };

    // Head positions.
    for (std::size_t i = 0; i < head_count; ++i) {
        cur_param = param_at(i);
        if (!match_nttp_slot_type(*args[i], primary_params, requested_args, i, spec_tp, out.spec_mapping,
                                  out.mapping_storage, st.target_info(), &out.spec_pack_mapping)) {
            return false;
        }
        if (!match_at(*args[i], *requested_args[i])) return false;
    }
    // Tail positions.
    if (tail_count > 0) {
        const std::size_t tail_base = requested_args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            cur_param = param_at(tail_base + k);
            if (!match_nttp_slot_type(*args[pack_pos + 1 + k], primary_params, requested_args,
                                      tail_base + k, spec_tp, out.spec_mapping,
                                      out.mapping_storage, st.target_info(), &out.spec_pack_mapping)) {
                return false;
            }
            if (!match_at(*args[pack_pos + 1 + k],
                          *requested_args[tail_base + k])) return false;
        }
    }
    cur_param = nullptr;
    // Pack position: collect middle args into the spec's pack mapping.
    if (pack_pos != SIZE_MAX) {
        // PackExpansion pattern's child is the per-element pattern.
        // For the common case `Ts...` the pattern is the bare pack
        // name; pattern matching at each element via deduce_pattern
        // covers more complex shapes like `T*...` if they appear.
        const Node& pack_pattern_holder = *args[pack_pos];
        if (pack_pattern_holder.children.empty()) return false;
        const Node& elem_pattern = *pack_pattern_holder.children[0];
        const std::vector<std::string_view> pack_names = expanded_spec_packs(spec, elem_pattern);
        if (pack_names.empty()) return false;
        // For each middle arg, run a per-element deduction. The pack
        // template name accumulates element bindings in pack_mapping
        // (a side-table not yet plumbed through SpecMatch; we use
        // spec_mapping's flat keyspace for now and rely on substitute
        // expanding pack-name references at template-pack call sites).
        std::vector<std::vector<const Node*>> pack_elements(pack_names.size());
        const std::size_t pack_end = requested_args.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (!match_nttp_slot_type(elem_pattern, primary_params, requested_args, i, spec_tp, out.spec_mapping,
                                      out.mapping_storage, st.target_info(), &out.spec_pack_mapping)) {
                return false;
            }
            SubstitutionMap dummy_map;
            std::vector<NodePtr> dummy_storage;
            if (spec_tp.empty()) {
                // Explicit spec with PackExpansion shouldn't really
                // happen (explicit specs have no template params, so
                // PackExpansion's pack ref would dangle). Require
                // literal type-eq nonetheless.
                if (!types_equal_with_identity(elem_pattern, *requested_args[i], st.target_info())) {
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
                    && elem_pattern.text == pack_names[0]) {
                    // Direct case: bare pack-name pattern. The
                    // element is the type itself.
                    pack_elements[0].push_back(requested_args[i]);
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
                                                out.mapping_storage, st.target_info(),
                                                /*strict_partial_spec=*/true)) {
                        return false;
                    }
                    for (std::size_t p = 0; p < pack_names.size(); ++p) {
                        const auto it_elem = elem_map.find(pack_names[p]);
                        if (it_elem == elem_map.end()) return false;
                        pack_elements[p].push_back(it_elem->second);
                        elem_map.erase(it_elem);
                    }
                    // Non-pack params deduced inside the pattern
                    // stay shared across elements — merge them back.
                    for (const auto& kv : elem_map) {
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
        for (std::size_t p = 0; p < pack_names.size(); ++p) {
            const auto [it, fresh] = out.spec_pack_mapping.emplace(pack_names[p], pack_elements[p]);
            if (fresh) continue;
            // Another argument deduced the pack too: the same elements.
            if (it->second.size() != pack_elements[p].size()) return false;
            for (std::size_t i = 0; i < pack_elements[p].size(); ++i) {
                if (!types_equal_with_identity(*it->second[i], *pack_elements[p][i], st.target_info())) return false;
            }
        }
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
            for (int depth = 0;; ++depth) {
                if (cur->kind == NodeKind::BuiltinType
                    && cur->keyword_id == KeywordId::Void) {
                    return true;
                }
                const Node* reduced = reduce_arg_once(*cur);
                if (!reduced || reduced == cur) break;
                if (depth == kArgReductionBackstop) {
                    note_arg_reduction_cut("void_t check");
                    break;
                }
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
        for (int depth = 0;; ++depth) {
            if (types_equal(*target, *cur)) return true;
            if (same_decl(*target, *cur)) return true;
            const Node* reduced = reduce_arg_once(*cur);
            if (!reduced || reduced == cur) break;
            if (depth == kArgReductionBackstop) {
                note_arg_reduction_cut("dependent_arg_agrees");
                break;
            }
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

// The spec's list as the standard sees it: written args plus the
// primary's defaults (#1280), and — when that misses — with every
// nested short template-id completed as well (`completed_spec_patterns`,
// c6f1p round 4). Written first, so the completion only ever turns a
// NON-match into a match: a pattern that is itself spelled short keeps
// matching an argument spelled the same way even where the completion
// is refused (a pack, an unpinned head, a missing default).
bool try_match_spec(SymbolTable& st,
                    const Declaration& primary,
                    const Declaration& spec,
                    const std::vector<const Node*>& requested_args,
                    SpecMatch& out) {
    if (!spec.specialization_args) return false;
    if (spec.specialization_args->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node* primary_params = nullptr;
    if (primary.template_decl_node
        && !primary.template_decl_node->children.empty()
        && primary.template_decl_node->children[0]
        && primary.template_decl_node->children[0]->kind
               == NodeKind::TemplateParamList) {
        primary_params = primary.template_decl_node->children[0].get();
    }
    if (try_match_spec_list(
            st, spec,
            completed_spec_args(primary, spec, requested_args.size()),
            requested_args, out, primary_params)) {
        return true;
    }
    std::vector<NodePtr> storage;
    const std::vector<const Node*> full = completed_spec_patterns(
        primary, spec, requested_args.size(), storage, st.target_info());
    if (storage.empty()) return false;
    SpecMatch retry;
    if (!try_match_spec_list(st, spec, full, requested_args, retry,
                             primary_params)) {
        return false;
    }
    for (NodePtr& n : storage) retry.mapping_storage.push_back(std::move(n));
    out = std::move(retry);
    return true;
}

}  // namespace

// #1618 — see specialize.h.
NodePtr complete_defaulted_template_args(const Node& arg, const target::TargetInfo& ti) {
    return fill_defaulted_args(arg, ti, nullptr);
}

NodePtr complete_defaulted_template_args(
    const Node& pattern, const std::unordered_set<std::string_view>* opaque, const target::TargetInfo& ti) {
    return fill_defaulted_args(pattern, ti, opaque);
}

// c6-r2 — see specialize.h.
const Declaration* class_template_primary(const Node& head) {
    return class_template_primary_of(head);
}

// w11-r2 — a matched specialisation's own non-type parameters carry
// their declared types into its body ([temp.arg.nontype]/2), exactly as
// the primary's do (`stamp_nttp_arguments`, instantiate.cpp): `N` of
// `template<long N> struct P<N, int>` bound to `2147483647` is a `long`.
static void stamp_spec_nttp_arguments(SpecMatch& m, const target::TargetInfo& ti) {
    const Node* td = m.spec ? m.spec->template_decl_node : nullptr;
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()) {
        return;
    }
    stamp_nttp_arguments({td->children[0].get()}, m.spec_mapping,
                         m.mapping_storage, ti, &m.spec_pack_mapping);
}

namespace semantics {
namespace {
int g_nttp_arg_evaluation_off = 0;   // pass guards (NttpArgEvaluationGuard)
int g_nttp_arg_reentry_off = 0;      // evaluations in progress (gc)
}  // namespace
bool nttp_arg_evaluation_suppressed() {
    return g_nttp_arg_evaluation_off > 0 || g_nttp_arg_reentry_off > 0;
}
void suppress_nttp_arg_evaluation(bool on) {
    if (on) {
        ++g_nttp_arg_evaluation_off;
    } else {
        --g_nttp_arg_evaluation_off;
    }
}
void suppress_nttp_arg_reentry(bool on) {
    if (on) {
        ++g_nttp_arg_reentry_off;
    } else {
        --g_nttp_arg_reentry_off;
    }
}
NttpArgEvaluationForeignQuestion::NttpArgEvaluationForeignQuestion()
    : saved_pass_(g_nttp_arg_evaluation_off) {
    g_nttp_arg_evaluation_off = 0;
}
NttpArgEvaluationForeignQuestion::~NttpArgEvaluationForeignQuestion() {
    g_nttp_arg_evaluation_off = saved_pass_;
}
}  // namespace semantics

namespace {

// H2 (#2135 #1763 #1574) — [temp.spec.partial.match]/2-3: a partial
// specialisation whose pattern MATCHES the arguments is a candidate only
// when (a) its associated constraints are satisfied and (b) substituting
// the deduced bindings into its argument list does not fail
// ([temp.deduct]/8 — `C<T, void_t<typename T::type>>`, `C<T, typename
// enable_if<P<T>>::type>`). Both are asked of the ONE predicate each
// question already has: `evaluate_constraint` for (a), the signature
// oracle `type_provably_ill_formed` for (b) — the very answers the
// function-template ranker reads. One-sided: an UNDECIDED constraint
// keeps the candidate (constraint.h's policy), a binding that still
// names a template parameter (a pick made while the request is itself
// dependent) asks nothing, and only a PROVEN substitution failure drops.
bool mapping_has_dependent_binding(const SpecMatch& m) {
    for (const auto& kv : m.spec_mapping) {
        if (kv.second && tree_has_dependent_name_ref(*kv.second)) return true;
    }
    for (const auto& kv : m.spec_pack_mapping) {
        for (const Node* e : kv.second) {
            if (e && tree_has_dependent_name_ref(*e)) return true;
        }
    }
    return false;
}

int g_spec_viability_depth = 0;

// A class partial specialisation's template-head clause is not wired
// into `associated_constraints` by the scope builder (that is the
// function-template path); the head is read by its one accessor. It
// carries the `C<T>` atoms of the type-constraints too (`template<C T>
// struct Y<T*>`, #2715). Read by the viability check AND by the
// constraint tie-break of the ordering (#2753), so both see one answer.
AssociatedConstraints spec_associated_constraints(const Declaration& spec) {
    AssociatedConstraints constraint = spec.associated_constraints();
    if (!constraint && spec.template_decl_node
        && spec.template_decl_node->kind == NodeKind::TemplateDecl) {
        constraint.head = template_head_constraint(*spec.template_decl_node);
    }
    return constraint;
}

bool matched_spec_is_viable(SymbolTable& st, const Declaration& spec,
                            const std::vector<const Node*>& requested_args,
                            const SpecMatch& m, bool* undecided) {
    // Explicit specialisations carry no constraint and nothing to
    // substitute; a self-referential constraint (a trait whose own
    // partial specialisation is constrained by itself) is ill-formed and
    // must not recurse without bound.
    if (spec.template_decl_node == nullptr || g_spec_viability_depth > 8) {
        return true;
    }
    if (mapping_has_dependent_binding(m)) return true;
    struct DepthGuard {
        DepthGuard() { ++g_spec_viability_depth; }
        ~DepthGuard() { --g_spec_viability_depth; }
    } guard;
    const Scope* scope = spec.owning_scope;
    AssociatedConstraints constraint = spec_associated_constraints(spec);
    if (constraint) {
        ConstraintResult cr = evaluate_associated_constraints(
            constraint, m.spec_mapping, m.spec_pack_mapping, st,
            scope);
        if (g_dbg_spec) {
            std::fprintf(stderr, "spec-match: constraint of %s sat=%d undecided=%d\n",
                         std::string(spec.name).c_str(), (int)cr.satisfied,
                         (int)cr.undecided);
        }
        if (!cr.undecided && !cr.satisfied) return false;
        if (cr.undecided) *undecided = true;   // #3002 — kept on a guess
    }
    if (spec.specialization_args
        && spec.specialization_args->kind == NodeKind::TemplateArgList) {
        std::size_t position = 0;
        bool behind_pack = false;
        for (const auto& a : spec.specialization_args->children) {
            const std::size_t at = position++;
            if (a && a->kind == NodeKind::PackExpansion) behind_pack = true;
            if (!a || a->kind == NodeKind::PackExpansion) continue;
            SubstitutionResult sub =
                substitute(*a, m.spec_mapping, m.spec_pack_mapping, st.target_info());
            // `ok == false` marks a non-name qualifier; the oracle
            // decides it (see `used_template_default_prunes`).
            if (!sub.tree || tree_has_dependent_name_ref(*sub.tree)) {
                continue;
            }
            // #2135 — the PATTERN is probed under the bindings (not the
            // substituted tree): a bound argument is the use site's own
            // and is never re-judged; only what the spec wrote can fail.
            if (type_provably_ill_formed_under(*a, m.spec_mapping,
                                               m.spec_pack_mapping, st,
                                               scope)) {
                if (g_dbg_spec) {
                    std::fprintf(stderr, "spec-match: argument of %s is a "
                                 "substitution failure\n",
                                 std::string(spec.name).c_str());
                }
                return false;
            }
            // A `decltype` takes no part in deduction; its type, once the
            // parameters are known, has to be the argument
            // ([temp.deduct.type]/4). Read where both are fundamental types.
            if (a->kind == NodeKind::DecltypeExpr && sub.ok && !behind_pack
                && at < requested_args.size() && requested_args[at]) {
                const NodePtr denoted = infer_decltype_type(*sub.tree, st, scope);
                const Node* pattern = denoted
                    ? peel_type_alias_chain(denoted.get(), st, scope, st.instance_registry())
                    : nullptr;
                const Node* argument = peel_type_alias_chain(requested_args[at], st, scope,
                                                             st.instance_registry());
                if (pattern && argument && pattern->kind == NodeKind::BuiltinType
                    && argument->kind == NodeKind::BuiltinType
                    && !ast_helpers::is_auto_builtin(*pattern)
                    && !types_equal(*pattern, *argument)) return false;
            }
        }
    }
    return true;
}

}  // namespace

bool binds_non_type_parameter(const Node* template_decl, std::size_t index) {
    if (!template_decl || template_decl->kind != NodeKind::TemplateDecl
        || template_decl->children.empty() || !template_decl->children[0]
        || template_decl->children[0]->kind != NodeKind::TemplateParamList
        || template_decl->children[0]->children.empty()) {
        return false;
    }
    const auto& params = template_decl->children[0]->children;
    const Node* param = params[std::min(index, params.size() - 1)].get();
    return param && param->kind == NodeKind::TemplateNonTypeParam
        && (index < params.size() || param->is_pack);
}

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
    bool kept_undecided = false;   // #3002 — see SpecMatch
    // #3268 — a proof that removes SOME candidates may promote one
    // that matched only through a non-deduced WILDCARD (deduce.h
    // `strict_wildcard_accept_count`): with four such specialisations
    // of `X` all "matching" `X<int, double>`, the old pick was the
    // primary (they tied), and cutting three of them on proof made the
    // fourth — no better proven — the pick. So when a proof cut
    // anything here and a kept candidate leaned on a wildcard, the
    // selection is the one made without the proofs: a proof changes
    // the outcome only where every candidate left is itself decided.
    const long cuts_before = g_member_alias_proof_cuts;
    bool kept_wildcard = false;
    for (Declaration* spec : specs) {
        Candidate cand;
        cand.spec = spec;
        bool undecided = false;
        const long wildcards_before = strict_wildcard_accept_count();
        if (try_match_spec(st, primary, *spec, requested_args, cand.match)
            && matched_spec_is_viable(st, *spec, requested_args, cand.match, &undecided)) {
            kept_undecided = kept_undecided || undecided;
            kept_wildcard = kept_wildcard
                || strict_wildcard_accept_count() != wildcards_before;
            matches.push_back(std::move(cand));
        }
    }
    if (g_member_alias_proofs_on && kept_wildcard && g_member_alias_proof_cuts != cuts_before) {
        struct ArmOff {
            ArmOff() { g_member_alias_proofs_on = false; }
            ~ArmOff() { g_member_alias_proofs_on = true; }
        } off;
        return select_specialization(st, primary, requested_args);
    }
    if (matches.empty()) {
        // #2171 — evaluate first (specialize.h): the pick on the
        // VALUES, through the ONE evaluate-first pick of #2058
        // (fold_variable_templates.h) — its trust / cut / cycle rules.
        SpecMatch again;
        bool undecided = false;
        if (semantics::pick_specialization_evaluating_args(
                st, primary, requested_args, again, &undecided)) {
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: evaluated a non-type "
                             "argument of %s, picking again\n",
                             std::string(primary.name).c_str());
            }
            return again;
        }
        none.undecided = undecided;   // #2172 — see SpecMatch
        return none;
    }
    if (matches.size() == 1) {
        SpecMatch out;
        out.spec = matches.front().spec;
        out.spec_mapping = std::move(matches.front().match.spec_mapping);
        out.spec_pack_mapping = std::move(matches.front().match.spec_pack_mapping);
        out.mapping_storage = std::move(matches.front().match.mapping_storage);
        out.constraint_undecided = kept_undecided;
        stamp_spec_nttp_arguments(out, st.target_info());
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
    // c6f1p round 4 — and completed at every DEPTH, by the one filler
    // the match uses (`ordering_patterns`): `D<A>` IS `D<A, int>`.
    std::vector<NodePtr> pattern_storage;
    std::deque<std::string> renamed_params;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        spec_args_cache[i] =
            ordering_patterns(st, primary, *matches[i].spec,
                              requested_args.size(), pattern_storage,
                              renamed_params, spec_tp_cache[i], st.target_info());
    }

    // #2753 — [temp.spec.partial.order]/1 orders the specialisations as
    // the rewritten function templates, so [temp.func.order]/6.4 applies:
    // when the PATTERNS are equivalent (each absorbs the other), the one
    // whose associated constraints are more constrained
    // ([temp.constr.order]) is more specialised — `template<flt T>
    // S<T*>` over `S<T*>`, `template<big T> U<T*>` over `template<num
    // T> U<T*>`. Without it neither dominated and the pick fell to the
    // PRIMARY. The constraints are compared under each candidate's own
    // deduced bindings, exactly as the function-template ranker's tier 5
    // does (overload.cpp): both sides then name the same use-site
    // arguments, and an unconstrained side is the trivially-true form,
    // so "constrained beats unconstrained" needs no special case.
    std::vector<AssociatedConstraints> constraint_cache(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
        constraint_cache[i] = spec_associated_constraints(*matches[i].spec);
    }
    auto more_specialized = [&](std::size_t i, std::size_t j) {
        if (patterns_more_specialized(spec_args_cache[i], spec_tp_cache[i],
                                      spec_args_cache[j], spec_tp_cache[j],
                                      st.target_info())) {
            return true;
        }
        if (!spec_tp_cache[i].empty() && !spec_tp_cache[j].empty()
            && nttp_types_more_specialized(
                *matches[i].spec->template_decl_node->children[0],
                *matches[i].spec->specialization_args,
                *matches[j].spec->template_decl_node->children[0],
                *matches[j].spec->specialization_args)
            && patterns_equivalent(spec_args_cache[i], spec_tp_cache[i], spec_args_cache[j],
                                   spec_tp_cache[j], st.target_info())) {
            return true;
        }
        if (!constraint_cache[i]) return false;   // cannot be MORE constrained
        if (!patterns_equivalent(spec_args_cache[i], spec_tp_cache[i],
                                 spec_args_cache[j], spec_tp_cache[j],
                                 st.target_info())) {
            return false;
        }
        return is_more_constrained(
            constraint_cache[i], matches[i].match.spec_mapping,
            matches[i].match.spec_pack_mapping,
            constraint_cache[j], matches[j].match.spec_mapping,
            matches[j].match.spec_pack_mapping, st,
            matches[i].spec->owning_scope);
    };

    // Only PARTIAL specialisations are ordered ([temp.spec.partial.match]
    // /1): an explicit one for these arguments IS the specialisation
    // ([temp.expl.spec]/1), whatever partial patterns match them too.
    std::size_t winner = SIZE_MAX;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        bool dominates_all = true;
        for (std::size_t j = 0; j < matches.size(); ++j) {
            if (i == j) continue;
            if (spec_tp_cache[i].empty() && !spec_tp_cache[j].empty()) continue;
            if (!more_specialized(i, j)) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            if (winner != SIZE_MAX) {
                SpecMatch amb;
                amb.ambiguous = true;
                amb.constraint_undecided = kept_undecided;
                return amb;
            }
            winner = i;
        }
    }
    if (winner == SIZE_MAX) {
        SpecMatch amb;
        amb.ambiguous = true;
        amb.constraint_undecided = kept_undecided;
        return amb;
    }
    SpecMatch out;
    out.spec = matches[winner].spec;
    out.spec_mapping = std::move(matches[winner].match.spec_mapping);
    out.spec_pack_mapping = std::move(matches[winner].match.spec_pack_mapping);
    out.mapping_storage = std::move(matches[winner].match.mapping_storage);
    out.constraint_undecided = kept_undecided;
    stamp_spec_nttp_arguments(out, st.target_info());
    return out;
}

// w31 / w110 — see specialize.h.
SpecMatch select_specialization_for_template_id(
        SymbolTable& st, const Declaration& cls, const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList
        || !cls.is_template || !cls.template_decl_node) {
        return SpecMatch{};
    }
    std::vector<const Node*> requested;
    for (const auto& c : tid.children[1]->children) {
        if (c) requested.push_back(c.get());
    }
    const Node& tdecl = *cls.template_decl_node;
    if (tdecl.kind == NodeKind::TemplateDecl && !tdecl.children.empty()
        && tdecl.children[0]
        && tdecl.children[0]->kind == NodeKind::TemplateParamList) {
        const Node& params = *tdecl.children[0];
        for (std::size_t k = requested.size(); k < params.children.size();
             ++k) {
            const Node* defv =
                ast_helpers::template_param_default(*params.children[k]);
            if (!defv) break;
            requested.push_back(defv);
        }
    }
    return select_specialization(st, cls, requested);
}

const Declaration* specialization_for_template_id(
        SymbolTable& st, const Declaration& cls, const Node& tid) {
    SpecMatch sm = select_specialization_for_template_id(st, cls, tid);
    return (sm.spec && sm.spec->introduced_scope) ? sm.spec : nullptr;
}
