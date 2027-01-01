#include "semantics/requirement_parameters.h"
#include "semantics/specialize.h"
#include "semantics/fold_variable_templates.h"

#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"

#include <algorithm>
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
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

// The scope holding a class's members (object_class.h). Redeclared
// here rather than included so this file keeps `struct Scope` /
// `struct Declaration` — object_class.h spells both `class` and the
// mismatched tags warn.
const Scope* class_scope_of(const Declaration& cls);

// #1030 — the instantiator's "this template argument was synthesised
// from a parameter DEFAULT" predicate (instantiate_keys.cpp; the live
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
// fall-through to the primary. Mirrors `instantiate_aliases.cpp`'s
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
long g_viability_limits = 0;
bool member_alias_proof_cut() {
    ++g_member_alias_proof_cuts;
    return false;
}

// #3268 — `V<int>::iterator`, `const V<int>::sz`, `V<int>::cls*`.
bool spells_member_of_instance(const Node& n) {
    if (n.kind == NodeKind::PointerType || n.kind == NodeKind::ReferenceType
        || n.kind == NodeKind::QualifiedType)
        return !n.children.empty() && n.children[0] && spells_member_of_instance(*n.children[0]);
    return n.kind == NodeKind::QualifiedName;
}

// `n` read through every alias, when that ends on a builtin type or on a class or an
// enumeration of a namespace, that is no template, behind pointers, references and
// cv-qualifiers; null for any other type and when that is not certain.
NodePtr plain_type(const Node& n, SymbolTable& st, int depth = 0) {
    if (depth > 16 || n.is_dependent) return nullptr;
    if (n.kind == NodeKind::BuiltinType)
        return n.children.empty() && n.keyword_id != KeywordId::Auto ? deep_copy(n) : nullptr;
    if (n.kind == NodeKind::PointerType || n.kind == NodeKind::ReferenceType
        || n.kind == NodeKind::QualifiedType) {
        if (n.children.size() != 1 || !n.children[0]) return nullptr;
        NodePtr inner = plain_type(*n.children[0], st, depth + 1);
        // `const (T&)`, `(T&)*`, `(T&)&`, `const (const T)` collapse or are no types
        if (!inner || inner->kind == NodeKind::ReferenceType
            || (n.kind == NodeKind::QualifiedType && inner->kind == NodeKind::QualifiedType))
            return nullptr;
        NodePtr copy = deep_copy(n);
        copy->children[0] = std::move(inner);
        return copy;
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->ast_node) {
        const Declaration& d = *n.resolved_decl;
        const NodeKind k = d.ast_node->kind;
        const bool outside = d.owning_scope && (d.owning_scope->kind == ScopeKind::Namespace
                                                || d.owning_scope->kind == ScopeKind::Global);
        if (k == NodeKind::ClassDecl || k == NodeKind::EnumDecl)
            return outside && !d.is_template && !d.specialization_of && !d.template_decl_node
                ? deep_copy(n) : nullptr;
        const Node* target = outside && !d.is_template ? ast_helpers::alias_target_of(*d.ast_node)
                                                       : nullptr;
        return target ? plain_type(*target, st, depth + 1) : nullptr;
    }
    if (n.kind != NodeKind::QualifiedName && n.kind != NodeKind::DecltypeExpr) return nullptr;
    const long undecided = undecided_alias_pick_count();
    NodePtr read = n.kind == NodeKind::QualifiedName ? reduce_member_alias_for_key(n, st) : nullptr;
    if (!read) read = alias_reduce_hook(st)(n);
    if (!read || undecided_alias_pick_count() != undecided) return nullptr;
    return plain_type(*read, st, depth + 1);
}

// `Box<int>`, or an alias of it.
bool names_class_specialization(const Node& written) {
    const Node* n = &written;
    for (int hop = 0; n && hop < 16; ++hop) {
        const Node* head = n->kind == NodeKind::TemplateId && !n->children.empty()
            ? n->children[0].get() : n;
        if (!head) return false;
        const Declaration* d = head->resolved_decl;
        if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty()
            && head->children.back()) d = head->children.back()->resolved_decl;
        if (!d || !d->ast_node) return false;
        if (n->kind == NodeKind::TemplateId)
            return d->is_template && d->ast_node->kind == NodeKind::ClassDecl;
        n = d->is_template ? nullptr : ast_helpers::alias_target_of(*d->ast_node);
    }
    return false;
}

// Are the two types one? Nothing when that is not certain.
std::optional<bool> same_plain_type(const Node& a, const Node& b, SymbolTable& st) {
    const NodePtr x = plain_type(a, st);
    const NodePtr y = x ? plain_type(b, st) : nullptr;
    if (!y) return x && names_class_specialization(b) ? std::optional(false) : std::nullopt;
    std::string xs, ys;
    const auto key = canonical::registry_key(st.target_info());
    if (!canonical::spell(*x, key, xs, canonical::Pos::Arg)
        || !canonical::spell(*y, key, ys, canonical::Pos::Arg) || xs.empty() || ys.empty())
        return std::nullopt;
    return xs == ys;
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
// `instantiate_aliases.cpp`'s `try_reduce_decltype_arg` fallback already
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

}  // namespace

std::vector<std::string_view> expanded_packs(const Node& param_list, const Node& pattern) {
    std::vector<std::string_view> out;
    std::unordered_set<std::string_view> packs;
    for (const auto& p : param_list.children) {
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

namespace {

std::vector<std::string_view> expanded_spec_packs(const Declaration& spec, const Node& pattern) {
    if (!spec.template_decl_node || spec.template_decl_node->children.empty()
        || !spec.template_decl_node->children[0]
        || spec.template_decl_node->children[0]->kind != NodeKind::TemplateParamList) {
        return {};
    }
    return expanded_packs(*spec.template_decl_node->children[0], pattern);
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
    const Node* bare = &bound0;
    for (int hop = 0; hop < 8; ++hop) {   // `const int`, `const CI` with `using CI = const int`
        const Node* peeled = peel_binding_aliases(bare);
        const Node* next = ast_helpers::peel_cv(peeled ? peeled : bare);
        if (!next || next == bare) break;
        bare = next;
    }
    const Node& bound = *bare;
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
    for (int i = 0; n && i < 16; ++i) {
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
// `default_filled_tids()`, is OVERLOADED — instantiate_keys.cpp's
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
// TemplateId is itself requested (instantiate_keys.cpp `build_mapping`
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
    // `T` with `struct T {};` outside is that class, in a default argument beside a specialization's own `T` too.
    if ((n.kind == NodeKind::NameRef || n.kind == NodeKind::TemplateId)
        && !n.text.empty() && names.count(n.text)
        && (!n.resolved_decl || n.resolved_decl->kind == DeclKind::TemplateParam)) {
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
//  * a default that spells one of the spec's own parameters by
//    coincidence (it would DEDUCE against the request instead of being
//    compared to it) stops the completion.
// A default that names a parameter of the primary (`class A =
// allocator<T>`) gets what the spec wrote for it; `storage` owns those.
// Top-level analogue of #1030's `strip_default_filled_args`, which does
// the same one level down inside a single argument.
std::vector<const Node*> completed_spec_args(const Declaration& primary,
                                             const Declaration& spec,
                                             std::size_t limit,
                                             std::vector<NodePtr>& storage,
                                             const target::TargetInfo& ti) {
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
    // `class A = allocator<T>`: `T` is what the specialisation wrote for it.
    std::unordered_set<std::string_view> foreign = spec_type_params(spec);
    std::unordered_set<std::string_view> own;
    SubstitutionMap bindings;
    for (std::size_t i = 0; i < prim_params->children.size(); ++i) {
        const Node* pn = prim_params->children[i]
            ? ast_helpers::template_param_name_node(*prim_params->children[i]) : nullptr;
        if (!pn) continue;
        own.insert(pn->text);
        foreign.erase(pn->text);
        if (i < args.size() && args[i]) bindings[pn->text] = args[i];
    }
    for (std::size_t i = args.size(); i < limit; ++i) {
        if (i >= prim_params->children.size()) break;
        if (!prim_params->children[i]) break;
        const Node* defv = ast_helpers::template_param_default(*prim_params->children[i]);
        if (!defv) break;
        if (mentions_any_name(*defv, foreign)) break;
        if (mentions_any_name(*defv, own)) {
            NodePtr filled = fill_default_arg(*defv, bindings, nullptr, spec_args, ti);
            if (!filled) break;
            defv = filled.get();
            storage.push_back(std::move(filled));
        }
        if (const Node* pn = ast_helpers::template_param_name_node(*prim_params->children[i]))
            bindings[pn->text] = defv;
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
    std::vector<const Node*> args = completed_spec_args(primary, spec, limit, storage, ti);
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

bool names_alias_template(const Node& n, const SymbolTable* st = nullptr);
bool holds_alias_template_id(const Node& n, const SymbolTable* st = nullptr);
// What an alias template-id stands for; null while its class does not decide that.
NodePtr alias_template_target(const Node& tid, SymbolTable* st);

}  // namespace

void expand_pattern_aliases(NodePtr& slot, const std::unordered_set<std::string_view>& own, SymbolTable* st) {
    for (int hop = 0; slot && names_alias_template(*slot, st) && hop < kArgReductionBackstop; ++hop) {
        NodePtr target = alias_template_target(*slot, st);
        if (!target) return;
        const std::function<bool(const Node&)> computed = [&](const Node& n) {
            return ((n.kind == NodeKind::QualifiedName || n.kind == NodeKind::DecltypeExpr) && mentions_any_name(n, own))
                || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && computed(*c); });
        };
        if (computed(*target)) return;
        for (const std::string_view name : own)
            if (mentions_any_name(*slot, {name}) && !mentions_any_name(*target, {name})) return;
        slot = std::move(target);
    }
    if (!slot || slot->kind == NodeKind::QualifiedName) return;
    for (NodePtr& c : slot->children)
        if (c) expand_pattern_aliases(c, own, st);
}

bool pattern_holds_alias_template(const Node& pattern) { return holds_alias_template_id(pattern); }

namespace {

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
    std::vector<const Node*> args = completed_spec_args(primary, spec, limit, storage, ti);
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
        expand_pattern_aliases(copy, tp_out, &st);
        reduce_pattern_aliases(copy, st);
        if (copy->kind != NodeKind::PackExpansion) {
            fill_short_arg_lists_rec(*copy, nullptr, ti);
        }
        a = copy.get();
        storage.push_back(std::move(copy));
    }
    return args;
}

thread_local const ArgumentValues* g_argument_values = nullptr;

const Node* parameter_list_of(const Declaration& primary) {
    const Node* t = primary.template_decl_node;
    return t && !t->children.empty() && t->children[0]
            && t->children[0]->kind == NodeKind::TemplateParamList ? t->children[0].get() : nullptr;
}

// `arg`, asked at position `at` of a template-id of `primary` whose other
// arguments are `requested`, with every value in it computed: null when that is
// not known. `own_value`: it needs the specialisation being picked.
NodePtr argument_with_values(SymbolTable& st, const Declaration& primary,
                             const std::vector<const Node*>& requested,
                             const Node& arg, std::size_t at, bool* own_value = nullptr);

bool is_value_expression(const Node& n) {
    switch (n.kind) {
        case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::TernaryExpr:
        case NodeKind::SizeofExpr: case NodeKind::SizeofType: case NodeKind::CallExpr:
        case NodeKind::CastExpr: case NodeKind::ParenExpr: case NodeKind::RequiresExpr: case NodeKind::NoexceptExpr:
            return true;
        case NodeKind::TemplateId: {   // `C<T>`, `vt<T>`
            const Declaration* d = n.children.empty() || !n.children[0] ? nullptr : pinned_decl(*n.children[0]);
            return d && (d->kind == DeclKind::Concept || d->kind == DeclKind::Variable);
        }
        default:
            return false;
    }
}

const Declaration* class_template_primary_of(const Node& head);

bool names_alias_template(const Node& n, const SymbolTable* st) {
    if (n.kind != NodeKind::TemplateId || n.children.empty() || !n.children[0]) return false;
    const Declaration* d = pinned_decl(*n.children[0]);
    if (d && d->template_decl_node && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) return true;
    return st && member_alias_template_of_class_template(n, *st);   // `W<int>::N<U>`
}

NodePtr alias_template_target(const Node& tid, SymbolTable* st) {
    if (st && member_alias_template_of_class_template(tid, *st)) return expand_member_alias_template(tid, *st);
    return expand_alias_template_pattern(tid, *pinned_decl(*tid.children[0]));
}

// Calls `f(slot, asked)` for each value inside the type `n` that is computed
// from the parameters `own`, `sizeof(T)` in `Bx<In<sizeof(T)>>` and in
// `int[sizeof(T)]`: `asked` is what the type `arg` has in the same place.
// Such a value deduces nothing ([temp.deduct.type]/5).
template <class F>
void for_each_computed_value(const Node& n, const Node& arg, const std::unordered_set<std::string_view>& own, F f) {
    if (n.kind != arg.kind) return;
    const auto computed = [&](const Node& v) {
        const Node* bare = ast_helpers::peel_parens(&v);
        return !(bare->kind == NodeKind::NameRef && own.count(bare->text)) && mentions_any_name(v, own);
    };
    const Declaration* head = n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]
        ? class_template_primary_of(*n.children[0]) : nullptr;
    for (std::size_t i = 0; i < n.children.size() && i < arg.children.size(); ++i) {
        const NodePtr& c = n.children[i];
        const NodePtr& a = arg.children[i];
        if (!c || !a) continue;
        if (n.kind == NodeKind::ArrayType && i == 1) {
            if (computed(*c)) f(c, *a);
        } else if (!head || c->kind != NodeKind::TemplateArgList) {
            for_each_computed_value(*c, *a, own, f);
        } else {
            for (std::size_t k = 0; k < c->children.size() && k < a->children.size(); ++k) {
                const NodePtr& v = c->children[k];
                if (!v || !a->children[k] || v->kind == NodeKind::PackExpansion) break;
                if (!binds_non_type_parameter(head->template_decl_node, k))
                    for_each_computed_value(*v, *a->children[k], own, f);
                else if (computed(*v)) f(v, *a->children[k]);
            }
        }
    }
}

// Is there such a value in the pattern `n`, or may there be one behind an alias?
bool holds_computed_value(const Node& n, const std::unordered_set<std::string_view>& own) {
    if (names_alias_template(n)) return mentions_any_name(n, own);
    bool found = false;
    for_each_computed_value(n, n, own, [&](const NodePtr&, const Node&) { found = true; });
    return found || std::any_of(n.children.begin(), n.children.end(),
                                [&](const NodePtr& c) { return c && holds_computed_value(*c, own); });
}

// The alias template-ids in `slot` as the types they stand for.
void expand_alias_template_ids(NodePtr& slot, SymbolTable& st, int depth = 0) {
    if (!slot || depth > 16) return;
    if (names_alias_template(*slot, &st)) {
        NodePtr target = alias_template_target(*slot, &st);
        if (!target) return;
        slot = std::move(target);
        return expand_alias_template_ids(slot, st, depth + 1);
    }
    for (NodePtr& c : slot->children) expand_alias_template_ids(c, st, depth);
    // `C<T&>` with `C<T>` for `const T` is `T&` ([dcl.ref]/1, [dcl.fct]/7).
    const Node* const inner = slot->children.empty() ? nullptr : slot->children[0].get();
    if (!inner) return;
    const bool reference = inner->kind == NodeKind::ReferenceType;
    if (slot->kind == NodeKind::QualifiedType && (reference || inner->kind == NodeKind::FunctionType)) {
        NodePtr type = std::move(slot->children[0]);
        slot = std::move(type);
    } else if (slot->kind == NodeKind::ReferenceType && reference) {
        NodePtr type = std::move(slot->children[0]);
        if (slot->punct_id == PunctuatorId::Amp) type->punct_id = PunctuatorId::Amp;
        slot = std::move(type);
    }
}

bool holds_alias_template_id(const Node& n, const SymbolTable* st) {
    return names_alias_template(n, st)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && holds_alias_template_id(*c, st); });
}

bool is_member_of_template(const Declaration& d);

// A template-id of a member of a class template, `base<int>::two<char>` or `B::two<char>` with `using B = base<int>;`.
bool is_id_of_member_of_template(const Node& n) {
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2 || !n.children[0]
        || n.children[0]->kind != NodeKind::QualifiedName) return false;
    const Declaration* const named = class_template_primary_of(*n.children[0]);
    return !named || is_member_of_template(*named);
}

// Gives `base<int>::two<char>` in `n` the default arguments that `base<int>` has for its `two`, in which a parameter of
// `base` may be, and the name `two` its template. Did anything change?
bool add_defaults_of_members(Node& n, SymbolTable& st) {
    bool changed = false;
    for (const NodePtr& c : n.children) changed = (c && add_defaults_of_members(*c, st)) || changed;
    if (!is_id_of_member_of_template(n)) return changed;
    const Declaration* named = nullptr;
    NodePtr whole = complete_member_template_id(n, st, &named);
    if (!whole) return changed;
    if (whole->children[1]->children.size() > n.children[1]->children.size()) {
        n.children[1] = std::move(whole->children[1]);
        changed = true;
    }
    // Which value an argument has, and whether it is the object itself, its parameter says: `const int& r = c`.
    if (!class_template_primary_of(*n.children[0])) {
        n.children[0]->children.back()->resolved_decl = named;
        changed = true;
    }
    auto&& args = n.children[1]->children;
    const auto& params = named->template_decl_node->children[0]->children;
    for (std::size_t i = 0; i < args.size(); ++i) {
        args[i]->is_default_filled_arg = false;   // or they are taken off again
        // `long N = sizeof(T)` is a `long`, and so is the 2 of `in<char, 2>` ([temp.arg.nontype]/2).
        if (i >= params.size() || params[i]->is_pack || params[i]->kind != NodeKind::TemplateNonTypeParam
            || params[i]->children.empty() || !params[i]->children[0] || semantics::nttp_param_is_reference(*params[i])) continue;
        NodePtr value = semantics::fold_template_arg(*args[i], st);
        const bool folded = value != nullptr;
        if (!folded && args[i]->kind == NodeKind::IntegerLit) value = deep_copy(*args[i]);
        const bool typed = value && value->kind == NodeKind::IntegerLit
            && semantics::stamp_literal_as_type(*value, *params[i]->children[0], st.target_info());
        if (!folded && (!typed || (value->type_modifiers == args[i]->type_modifiers && value->int_value == args[i]->int_value))) continue;
        args[i] = std::move(value);
        changed = true;
    }
    return changed;
}

bool holds_id_of_member_of_template(const Node& n) {
    return is_id_of_member_of_template(n)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_id_of_member_of_template(*c); });
}

NodePtr with_defaults_of_members(const Node& type, SymbolTable& st) {
    if (!holds_id_of_member_of_template(type) || tree_has_dependent_name_ref(type)) return nullptr;
    NodePtr out = deep_copy(type);
    if (!add_defaults_of_members(*out, st)) return nullptr;
    semantics::fold_template_arg_constants(*out, st);   // `int N = int(sizeof(T))`
    return out;
}

bool try_match_spec_list(SymbolTable& st,
                         const Declaration& spec,
                         const std::vector<const Node*>& args,
                         const std::vector<const Node*>& requested_args,
                         SpecMatch& out,
                         const Declaration& primary,
                         bool concrete = false) {
    const Node* const primary_params = parameter_list_of(primary);
    // `concrete`: `args` hold no parameter, as an explicit specialisation's.
    const std::unordered_set<std::string_view> spec_tp =
        concrete ? std::unordered_set<std::string_view>{} : spec_type_params(spec);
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
        // the ALIAS's own scope, by the one authority (deduce_decltype.cpp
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
    // identity) nor overload_types.cpp's `spell_tid_canonical` (scope-walk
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
        return semantics::try_fold_constant(c, fold_ti) != nullptr
            || semantics::is_enumeration_value(c, fold_ti);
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
    // The type an argument names, `int&` for `const decltype((v))` too.
    auto denoted = [&](const Node& a) -> NodePtr {
        return a.kind == NodeKind::QualifiedType ? collapsed_reference_argument(a, st) : alias_reduce_hook(st)(a);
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
        // instantiate_keys.cpp: an alias-template-id, a `decltype(expr)` of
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
        if (NodePtr t = denoted(a)) {
            const Node* raw = t.get();
            out.mapping_storage.push_back(std::move(t));
            return raw;
        }
        if (const Node* t = decltype_declared_type(a)) return t;
        if (const Node* t = peel_alias_once(a)) return t;
        if (const Node* t = peel_member_alias(a)) return t;
        if (NodePtr t = with_defaults_of_members(a, st)) {
            const Node* raw = t.get();
            out.mapping_storage.push_back(std::move(t));
            return raw;
        }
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
    std::size_t cur_at = 0;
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
        // The pattern stands as written, `S<int(sizeof(C) == 4), T*>`: the
        // fold of template arguments comes after the first pick.
        const auto& ti = st.target_info();
        auto value = [&](const Node& n) {
            auto v = canonical::enumeration_nttp_value(n, ti);
            if (!v) {
                const NodePtr folded = semantics::fold_template_arg(n, st);
                v = semantics::nttp_value(folded ? *folded : n, ti);
            }
            // `P(Id<char>::v)`, `P(Same<int, int>)`
            if (!v && !tree_has_dependent_name_ref(n) && !mentions_any_name(n, spec_tp)) {
                if (const NodePtr known = argument_with_values(st, primary, requested_args, n, cur_at))
                    v = semantics::nttp_value(*known, ti);
            }
            return v;
        };
        auto literal_type = [&](const Node& n) {
            auto type = semantics::nttp_literal_type(n, ti);
            const Node* bare = &n;
            while (bare->kind == NodeKind::ParenExpr && bare->children.size() == 1
                   && bare->children[0]) bare = bare->children[0].get();
            if (!type && (bare->kind == NodeKind::SizeofExpr || bare->kind == NodeKind::SizeofType
                          || bare->kind == NodeKind::BinaryOp || bare->kind == NodeKind::UnaryOp
                          || bare->kind == NodeKind::CallExpr)) {
                if (const NodePtr folded = semantics::fold_template_arg(n, st))
                    type = semantics::nttp_literal_type(*folded, ti);
            }
            return type;
        };
        if (ident == semantics::NttpIdentity::Value) {
            if (const auto pv = value(pattern)) {
                if (const auto av = value(arg)) {
                    value_decided = true;
                    return *pv == *av;
                }
            }
        } else if (ident == semantics::NttpIdentity::TypedValue
                   && semantics::nttp_identity_of_argument(*cur_param, pattern)
                       == semantics::NttpIdentity::TypedValue
                   && semantics::nttp_identity_of_argument(*cur_param, arg)
                       == semantics::NttpIdentity::TypedValue) {
            const auto pt = literal_type(pattern);
            const auto at = pt ? literal_type(arg) : std::nullopt;
            if (pt && at) {
                value_decided = true;
                if (!(*pt == *at)) return false;
                const auto pv = value(pattern);
                const auto av = value(arg);
                if (pv && av) return *pv == *av;
                value_decided = false;
            }
        }
        // `struct G<&f>` for `G<f>`, `struct A<nullptr>` for `A<(int*)0>`.
        if (cur_param && !mentions_any_name(pattern, spec_tp)
            && canonical::same_nttp_argument(pattern, arg, *cur_param, ti,
                                             tj < requested_args.size() ? requested_args[tj] : nullptr)) {
            value_decided = true;
            return true;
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
        if (g_member_alias_proofs_on && spells_member_of_instance(pattern)
            && !mentions_any_name(pattern, spec_tp)) {
            if (const auto same = same_plain_type(pattern, arg, st)) {
                value_decided = true;   // no reduction of the argument changes it
                return *same || member_alias_proof_cut();
            }
        }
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
        const SubstitutionMap saved_map = out.spec_mapping;
        const SubstitutionPackMap saved_pack = out.spec_pack_mapping;
        const auto deduced_from = [&](const Node& written) {
            if (deduce_pattern_public(written, arg, spec_tp,
                                      out.spec_mapping,
                                      out.mapping_storage, st.target_info(),
                                      /*strict_partial_spec=*/true,
                                      &out.spec_pack_mapping)) {
                return true;
            }
            out.spec_mapping = saved_map;
            out.spec_pack_mapping = saved_pack;
            return false;
        };
        if (deduced_from(pattern)) return true;
        // `In<sizeof(Bx<T>)>` for `In<1>`: `non_deduced_argument_differs`
        // compares the value once `T` is known.
        if (!holds_computed_value(pattern, spec_tp)) return false;
        NodePtr given = deep_copy(pattern);
        expand_alias_template_ids(given, st);
        bool computed = false;
        for_each_computed_value(*given, arg, spec_tp, [&](const NodePtr& value, const Node& asked) {
            const_cast<NodePtr&>(value) = deep_copy(asked);   // of the copy `given`
            computed = true;
        });
        if (!computed || !deduced_from(*given)) return false;
        out.mapping_storage.push_back(std::move(given));
        out.values_not_compared.push_back(cur_at);
        return true;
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
        if (NodePtr t = denoted(a)) {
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
        if (!core) return nullptr;
        NodePtr reduced;
        if (core->kind == NodeKind::TemplateId) {
            reduced = try_reduce_alias_template_id(*core, st);
        } else if (core->kind == NodeKind::QualifiedName || core->kind == NodeKind::NameRef) {
            // `const typename Id<const C>::type` too.
            for (int hop = 0; core && hop < 8 && core->kind != NodeKind::QualifiedType; ++hop) {
                const Node* const next = reduce_arg_once(*core);
                core = next == core ? nullptr : next;
            }
            if (core) reduced = deep_copy(*core);
        }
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
    auto match_type_at = [&](const Node& pattern, const Node& arg) -> bool {
        if (NodePtr merged = merge_alias_template_cv(pattern, arg)) {
            const Node* raw = merged.get();
            out.mapping_storage.push_back(std::move(merged));
            if (match_once(pattern, *raw)) return true;
        }
        if (match_once(pattern, arg)) return true;
        // `Tr<X*>::n + 1` deduces nothing; `non_deduced_argument_differs`
        // compares its value.
        if (is_value_expression(pattern) && mentions_any_name(pattern, spec_tp)) return true;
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
                // (`in<char, E(2)>` and `in<char, E::b>` are one type.)
                if (bound && given && same_deduction(pattern.text, *bound, *given, st.target_info())) {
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

    // The pattern `Id<const T&>` is matched as the type it stands for, `T&` ([temp.alias]/2).
    auto match_at = [&](const Node& written, const Node& arg) -> bool {
        NodePtr pattern = with_defaults_of_members(written, st);
        if (!pattern && !holds_alias_template_id(written, &st)) return match_type_at(written, arg);
        if (!pattern) pattern = deep_copy(written);
        expand_alias_template_ids(pattern, st);
        out.mapping_storage.push_back(std::move(pattern));
        return match_type_at(*out.mapping_storage.back(), arg);
    };

    // Head positions.
    for (std::size_t i = 0; i < head_count; ++i) {
        cur_param = param_at(i);
        cur_at = i;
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
            cur_at = tail_base + k;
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
                    // not the deduced pointee (char). The binding is taken
                    // out of the map after each element; those of the other
                    // parameters stay.
                    cur_param = param_at(i);
                    cur_at = i;
                    if (!match_at(elem_pattern, *requested_args[i])) return false;
                    for (std::size_t p = 0; p < pack_names.size(); ++p) {
                        const auto it_elem = out.spec_mapping.find(pack_names[p]);
                        if (it_elem == out.spec_mapping.end()) return false;
                        pack_elements[p].push_back(it_elem->second);
                        out.spec_mapping.erase(it_elem);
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
                if (!same_deduction(pack_names[p], *it->second[i], *pack_elements[p][i], st.target_info()))
                    return false;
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
        // (`HasGo<T, decltype(void(&T::go))>`), and deduce_pattern.cpp treats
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

// `template <> struct S<…>`: a specialisation with a head and no parameter.
bool is_explicit_specialization(const Declaration& spec) {
    const Node* const td = spec.template_decl_node;
    return td && !td->children.empty() && td->children[0]
        && td->children[0]->kind == NodeKind::TemplateParamList
        && td->children[0]->children.empty();
}

// Is there a value in the argument `n` that is no literal yet, `In<In<3>::v>`, `int[sizeof(C)]`?
// `value`: it is given to a non-type parameter.
bool holds_value_to_compute(const Node& n, bool value) {
    if (value) {
        const Node& v = *ast_helpers::peel_parens(&n);
        return v.kind != NodeKind::IntegerLit && v.kind != NodeKind::BoolLit && v.kind != NodeKind::CharLit
            && v.kind != NodeKind::NameRef;
    }
    if (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::PackExpansion) return false;
    const Declaration* const head = n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0]
        ? class_template_primary_of(*n.children[0]) : nullptr;
    const Node& list = head && n.children[1] ? *n.children[1] : n;
    for (std::size_t i = 0; i < list.children.size(); ++i)
        if (list.children[i] && holds_value_to_compute(*list.children[i],
                head ? binds_non_type_parameter(head->template_decl_node, i) : n.kind == NodeKind::ArrayType && i == 1))
            return true;
    return false;
}

// `template <class U> struct S<In<In<3>::v>, U>` is `S<In<3>, U>`: such an argument of `list`, the list of
// `spec`, is compared by its value with an argument that has none left to compute.
void compute_written_values(SymbolTable& st, const Declaration& primary, const Declaration& spec,
                            std::vector<const Node*>& list, const std::vector<const Node*>& requested_args,
                            std::vector<NodePtr>& storage) {
    for (std::size_t i = 0; i < list.size() && i < requested_args.size(); ++i) {
        if (!list[i] || !requested_args[i] || list[i]->kind == NodeKind::PackExpansion) return;
        const bool alias = holds_alias_template_id(*list[i], &st);
        if ((!alias && !holds_value_to_compute(*list[i], binds_non_type_parameter(primary.template_decl_node, i)))
            || mentions_any_name(*list[i], spec_type_params(spec))) continue;
        NodePtr read = alias ? deep_copy(*list[i]) : nullptr;
        expand_alias_template_ids(read, st);   // `S<A<3>>` for `template <int N> using A = In<In<N>::v>;`
        const Node& arg = read ? *read : *list[i];
        const bool value = binds_non_type_parameter(primary.template_decl_node, i);
        if (!holds_value_to_compute(arg, value) || holds_value_to_compute(*requested_args[i], value)
            || tree_has_dependent_name_ref(*requested_args[i])) continue;
        NodePtr computed = argument_with_values(st, primary, requested_args, arg, i, nullptr);
        if (!computed) continue;
        list[i] = computed.get();
        storage.push_back(std::move(computed));
    }
}

// `template <> struct S<int>` of `template <class T, class U = In<sizeof(T)>> struct S` is
// `S<int, In<4>>`: the default argument is compared by the value of its expression. Asked for an
// explicit specialization, whose completed list names no parameter.
bool matches_by_the_values_of_its_defaults(SymbolTable& st, const Declaration& primary, const Declaration& spec,
                                           const std::vector<const Node*>& full,
                                           const std::vector<const Node*>& requested_args,
                                           std::vector<NodePtr>& storage, SpecMatch& out) {
    const std::size_t written = spec.specialization_args->children.size();
    if (!is_explicit_specialization(spec) || written >= full.size()
        || std::find(full.begin(), full.end(), nullptr) != full.end()) return false;
    std::vector<const Node*> evaluated = full;
    for (std::size_t i = written; i < full.size(); ++i) {
        NodePtr value = argument_with_values(st, primary, full, *full[i], i, nullptr);
        if (!value) return false;
        evaluated[i] = value.get();
        storage.push_back(std::move(value));
    }
    return try_match_spec_list(st, spec, evaluated, requested_args, out, primary);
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
    std::vector<NodePtr> storage;
    std::vector<const Node*> list = completed_spec_args(primary, spec, requested_args.size(), storage, st.target_info());
    compute_written_values(st, primary, spec, list, requested_args, storage);
    if (try_match_spec_list(st, spec, list, requested_args, out, primary)) {
        for (NodePtr& n : storage) out.mapping_storage.push_back(std::move(n));
        return true;
    }
    storage.clear();
    std::vector<const Node*> full = completed_spec_patterns(
        primary, spec, requested_args.size(), storage, st.target_info());
    compute_written_values(st, primary, spec, full, requested_args, storage);
    SpecMatch retry;
    if ((storage.empty() || !try_match_spec_list(st, spec, full, requested_args, retry, primary))
        && !matches_by_the_values_of_its_defaults(st, primary, spec, full, requested_args, storage, retry)) {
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
// the primary's do (`stamp_nttp_arguments`, instantiate_values.cpp): `N` of
// `template<long N> struct P<N, int>` bound to `2147483647` is a `long`.
static void stamp_spec_nttp_arguments(SpecMatch& m, const target::TargetInfo& ti) {
    const Node* td = m.spec ? m.spec->template_decl_node.get() : nullptr;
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

// Does a `decltype` in `n` call an unqualified name, or apply an operator, a cast or `new`? What
// that means depends on the members and friends of the operands' classes.
bool decltype_asks_classes(const Node& n, bool inside = false) {
    inside |= n.kind == NodeKind::DecltypeExpr;
    if (inside) {
        switch (n.kind) {
        case NodeKind::CallExpr:
            if (!n.children.empty() && n.children[0] && n.children[0]->kind == NodeKind::NameRef) return true;
            break;
        case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp: case NodeKind::BinaryOp:
        case NodeKind::SubscriptExpr: case NodeKind::TernaryExpr: case NodeKind::FoldExpr:
        case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::NewExpr: case NodeKind::DeleteExpr:
            return true;
        default: break;
        }
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [inside](const NodePtr& c) { return c && decltype_asks_classes(*c, inside); });
}

bool matched_spec_is_viable(SymbolTable& st, const Declaration& primary, const Declaration& spec,
                            const std::vector<const Node*>& requested_args,
                            const SpecMatch& m, bool* undecided) {
    // Explicit specialisations carry no constraint and nothing to
    // substitute; a self-referential constraint (a trait whose own
    // partial specialisation is constrained by itself) is ill-formed and
    // must not recurse without bound.
    if (spec.template_decl_node == nullptr) return true;
    if (g_spec_viability_depth > 8) {
        ++g_viability_limits;
        return true;
    }
    if (mapping_has_dependent_binding(m)) return true;
    struct DepthGuard {
        DepthGuard() { ++g_spec_viability_depth; }
        ~DepthGuard() { --g_spec_viability_depth; }
    } guard;
    const DecltypeAnswersKept kept;
    const Scope* scope = spec.owning_scope;
    const SubstitutionContext written_in(st.scope_for(spec.template_decl_node));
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
            const long asked = class_requests_waited_for();
            if (type_provably_ill_formed_under(*a, m.spec_mapping,
                                               m.spec_pack_mapping, st,
                                               scope, wanted_by_parameter(ast_helpers::template_param_for_argument(
                                                          primary.template_decl_node, at)), undecided)) {
                if (g_dbg_spec) {
                    std::fprintf(stderr, "spec-match: argument of %s is a "
                                 "substitution failure\n",
                                 std::string(spec.name).c_str());
                }
                return false;
            }
            // The answer needs a class that is not made yet.
            if (class_requests_waited_for() != asked) *undecided = true;
            if (decltype_asks_classes(*a)) {
                for (const auto& [name, bound] : m.spec_mapping)
                    if (bound && request_associated_classes(*bound, st, scope)) *undecided = true;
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

namespace {

// ---- Patterns that name the ENCLOSING class template (#3262, #1745) ----
//
// A partial specialisation of a member template belongs to each instance
// of the enclosing class template with that instance's arguments in its
// pattern ([temp.spec.partial.member]): in `Out<int>`, `template<class U>
// struct M<U, In>` is the specialisation for `<U, Out<int>::In>`, and
// `In<Tm<U, R...>>` in `Outer<V2>` is `In<V2<U, R...>>`. The declaration
// the scope builder files is the class template's own, with `In` and `Tm`
// as written, which no argument of an instance matches.

// The class whose body the scope `s` is (through the scopes of template
// heads); null at namespace scope.
const Declaration* class_of_scope(const Scope* s) {
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
}

// Does `d` denote one class of a class template (`Out<int>`), not a
// partial specialisation, which is a template itself?
bool is_one_specialization(const Declaration& d) {
    if (!d.specialization_of) return false;
    const Node* td = d.template_decl_node;
    return !td || td->children.empty() || !td->children[0]
           || td->children[0]->kind != NodeKind::TemplateParamList
           || td->children[0]->children.empty();
}

// One enclosing class: as declared around the member template, and as the
// instance the template is named through. They are one declaration for the
// copy of the member template an instance declares; its patterns have the
// arguments of the instance already, but still name members as written.
// Without an instance, `written`: the component `Out<int>` / `H` that names
// it, and `type`: the class (`Out<int>::H`).
struct EnclosingLevel {
    const Declaration* pattern = nullptr;
    const Declaration* instance = nullptr;
    const Node* written = nullptr;
    NodePtr type;
};

// The name a class is declared with; an instance's own is its key.
std::string_view class_name_of(const Declaration& cls) {
    return cls.specialization_of ? cls.specialization_of->name : cls.name;
}

// The enclosing classes of `primary` within its outermost class template,
// innermost first; empty when `enclosing` is not an instance of them.
std::vector<EnclosingLevel> enclosing_levels(const Declaration& primary,
                                             const Declaration* enclosing) {
    std::vector<EnclosingLevel> out;
    const Declaration* p = class_of_scope(primary.owning_scope);
    const Declaration* i = enclosing;
    while (p) {
        if (!i) return {};
        const Declaration* of = i->specialization_of;
        if (p != i
            && (of ? p != of && p->specialization_of != of
                   : p->name != i->name)) {
            return {};
        }
        out.emplace_back();
        out.back().pattern = p;
        out.back().instance = i;
        p = class_of_scope(p->owning_scope);
        i = class_of_scope(i->owning_scope);
    }
    return out;
}

// One component of a path: `Out<int>` or `In` of `Out<int>::In`.
struct PathComponent {
    const Node* name = nullptr;
    const Node* args = nullptr;
    const Declaration* pin = nullptr;
};
void append_path_components(const Node& n, std::vector<PathComponent>& out) {
    if (n.kind == NodeKind::QualifiedName) {
        for (const auto& c : n.children) {
            if (c) append_path_components(*c, out);
        }
        if (!out.empty() && !out.back().pin) out.back().pin = n.resolved_decl;
        return;
    }
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
        && n.children[0]) {
        append_path_components(*n.children[0], out);
        if (!out.empty()) out.back().args = n.children[1].get();
        return;
    }
    out.push_back({&n, nullptr, n.resolved_decl});
}

NodePtr node_at(NodeKind kind, const Node& at) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = at.start_loc;
    n->end_loc = at.end_loc;
    n->tu_index = at.tu_index;
    return n;
}

// `qualifier::member` as one flat path.
NodePtr path_to_member(NodePtr qualifier, NodePtr member, const Node& at) {
    NodePtr qn = node_at(NodeKind::QualifiedName, at);
    if (qualifier->kind == NodeKind::QualifiedName) {
        for (auto& c : qualifier->children) qn->children.push_back(std::move(c));
    } else {
        qn->children.push_back(std::move(qualifier));
    }
    qn->children.push_back(std::move(member));
    return qn;
}

// The same for a class that has no instance, by the type that names it.
std::vector<EnclosingLevel> enclosing_levels(const Declaration& primary,
                                             const Node& written) {
    std::vector<PathComponent> path;
    append_path_components(written, path);
    std::vector<EnclosingLevel> out;
    std::vector<NodePtr> components;
    std::size_t at = path.size();
    for (const Declaration* p = class_of_scope(primary.owning_scope); p;
         p = class_of_scope(p->owning_scope)) {
        if (at == 0) return {};
        const PathComponent& c = path[--at];
        const bool is_template = p->template_decl_node || p->specialization_of;
        if (c.name->kind != NodeKind::NameRef
            || c.name->text != class_name_of(*p)
            || is_template != (c.args != nullptr)) {
            return {};
        }
        const Declaration* named =
            p->specialization_of ? p->specialization_of : p;
        // The outermost name must be that class, not a namesake.
        if (!class_of_scope(p->owning_scope)) {
            const Declaration* pin = c.pin;
            if (pin && pin->specialization_of) pin = pin->specialization_of;
            if (!pin || (pin != named
                         && (pin->name != named->name
                             || pin->owning_scope != named->owning_scope))) {
                return {};
            }
        }
        NodePtr head = node_at(NodeKind::NameRef, *c.name);
        head->text = c.name->text;
        head->resolved_decl = const_cast<Declaration*>(named);
        if (c.args) {
            NodePtr tid = node_at(NodeKind::TemplateId, *c.name);
            tid->children.push_back(std::move(head));
            tid->children.push_back(deep_copy(*c.args));
            head = std::move(tid);
        }
        components.push_back(std::move(head));
        out.emplace_back();
        out.back().pattern = p;
    }
    for (std::size_t i = out.size(); i-- > 0;) {
        NodePtr self = deep_copy(*components[i]);
        out[i].type = i + 1 == out.size()
            ? std::move(self)
            : path_to_member(deep_copy(*out[i + 1].type), std::move(self),
                             written);
        const Node* last = out[i].type.get();
        if (last->kind == NodeKind::QualifiedName) {
            last = last->children.back().get();
        }
        out[i].written = last;
    }
    return out;
}

}  // namespace

// See specialize.h.
NodePtr semantics::instance_type_node(const Declaration& inst, const Node& at,
                           const InstanceRegistry* reg) {
    const Declaration& named =
        inst.specialization_of ? *inst.specialization_of : inst;
    NodePtr head = node_at(NodeKind::NameRef, at);
    head->text = named.name;
    head->resolved_decl = const_cast<Declaration*>(&named);
    if (const Declaration* outer = class_of_scope(inst.owning_scope)) {
        NodePtr qualifier = semantics::instance_type_node(*outer, at, reg);
        if (!qualifier) return nullptr;
        head = path_to_member(std::move(qualifier), std::move(head), at);
    }
    if (!inst.specialization_of) return head;
    const Node* args = instance_argument_list(inst, reg);
    if (!args) return nullptr;
    NodePtr tid = node_at(NodeKind::TemplateId, at);
    tid->children.push_back(std::move(head));
    tid->children.push_back(deep_copy(*args));
    return tid;
}

namespace {

// The parameters of the class template `of` for the complete list `args`.
bool bind_class_parameters(const Declaration& of,
                           const std::vector<const Node*>& args,
                           SubstitutionMap& map, SubstitutionPackMap& packs) {
    const Node* td = of.template_decl_node;
    if (!td || td->children.empty() || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = td->children[0]->children;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const std::string_view name =
            ast_helpers::template_param_name(*params[i]);
        if (params[i]->is_pack) {
            if (i + 1 != params.size()) return false;
            std::vector<const Node*> rest;
            for (std::size_t k = i; k < args.size(); ++k) rest.push_back(args[k]);
            if (!name.empty()) packs.emplace(name, std::move(rest));
            return true;
        }
        if (i >= args.size() || !args[i]
            || args[i]->kind == NodeKind::PackExpansion) {
            return false;
        }
        if (!name.empty()) map.emplace(name, args[i]);
    }
    return args.size() <= params.size();
}

// The names a specialisation's pattern takes from the enclosing classes.
class EnclosingPatternBinder {
public:
    EnclosingPatternBinder(SymbolTable& st, const Declaration& primary,
                           const EnclosingInstance& enclosing)
        : st_(st),
          primary_(primary),
          levels_(enclosing.instance
                      ? enclosing_levels(primary, enclosing.instance)
                      : enclosing_levels(primary, *enclosing.written)) {}

    bool applies() const { return !levels_.empty(); }

    // `pattern` as the enclosing instance has it; null when it names
    // nothing of the enclosing classes. `own`: the specialisation's
    // parameters, which hide every enclosing name.
    NodePtr bind(const Node& pattern,
                 const std::unordered_set<std::string_view>& own) {
        if (!mapped_) {
            mapped_ = true;
            for (const EnclosingLevel& l : levels_) add_arguments(l);
        }
        changed_ = false;
        NodePtr copy = deep_copy(pattern);
        rewrite(copy, own);
        if (!changed_ || failed_) return nullptr;
        SubstitutionResult sub =
            substitute(*copy, map_, packs_, st_.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    }

private:
    void add_arguments(const EnclosingLevel& l) {
        if (l.pattern == l.instance) return;
        const InstanceRegistry* reg = st_.instance_registry();
        const Declaration* of = nullptr;
        const Node* args = nullptr;
        EnclosingInstance outer;
        if (l.instance) {
            of = l.instance->specialization_of;
            if (!of) return;
            if (l.pattern == of) {
                augment_class_template_bindings(l.instance, map_, packs_,
                                                storage_, st_, reg);
                return;
            }
            args = instance_argument_list(*l.instance, reg);
            outer.instance = class_of_scope(l.instance->owning_scope);
        } else {
            if (l.written->kind != NodeKind::TemplateId) return;
            of = l.pattern->specialization_of ? l.pattern->specialization_of
                                              : l.pattern;
            NodePtr full = fill_defaulted_args(*l.written, st_.target_info());
            storage_.push_back(full ? std::move(full) : deep_copy(*l.written));
            args = storage_.back()->children[1].get();
        }
        std::vector<const Node*> requested;
        if (args) {
            for (const auto& a : args->children) requested.push_back(a.get());
        }
        // The body of a partial specialisation of the enclosing class: its
        // own parameters, as the enclosing arguments deduce them. The body
        // of the primary, of a class with no instance: no specialisation
        // may take the arguments.
        if (!st_.specializations_of(of).empty()) {
            SpecMatch m = select_specialization(st_, *of, requested, outer);
            if (m.spec != (l.pattern == of ? nullptr : l.pattern)
                || (!m.spec && args && tree_has_dependent_name_ref(*args))) {
                failed_ = true;
                return;
            }
            if (m.spec) {
                for (const auto& kv : m.spec_mapping) map_.emplace(kv);
                for (const auto& kv : m.spec_pack_mapping) packs_.emplace(kv);
                for (NodePtr& n : m.mapping_storage) {
                    storage_.push_back(std::move(n));
                }
                return;
            }
        }
        failed_ = failed_ || !bind_class_parameters(*of, requested, map_, packs_);
    }

    // The class the level `l` is, as a type.
    NodePtr type_of(const EnclosingLevel& l, const Node& at) {
        return l.instance
            ? semantics::instance_type_node(*l.instance, at, st_.instance_registry())
            : deep_copy(*l.type);
    }
    // The template the class of `l` is made from; null for a plain class.
    static const Declaration* template_of(const EnclosingLevel& l) {
        if (l.instance) return l.instance->specialization_of;
        return l.pattern->specialization_of ? l.pattern->specialization_of
            : l.pattern->template_decl_node ? l.pattern : nullptr;
    }

    // `M::k` within the member template `M`: its injected-class-name, an instance of it.
    bool is_primary(const Node& n) const { return n.kind == NodeKind::NameRef && n.text == primary_.name; }

    // The member or the class itself that the name `n` stands for.
    NodePtr enclosing_name(const Node& n) {
        for (const EnclosingLevel& l : levels_) {
            const Declaration* d = n.resolved_decl;
            if (d ? d == l.pattern || d == template_of(l)
                  : n.text == class_name_of(*l.pattern)) {
                return type_of(l, n);
            }
            const Scope* body = class_scope_of(*l.pattern);
            if (!body) continue;
            if (d) {
                if (class_of_scope(d->owning_scope) != l.pattern) continue;
            } else {
                const auto* found = body->find_direct(n.text);
                if (!found || found->empty()) continue;
                d = found->front();
            }
            const Node* target = d->ast_node && !d->template_decl_node
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (target && alias_depth_ < 16) {
                NodePtr read = deep_copy(*target);
                ++alias_depth_;
                rewrite(read, {});
                --alias_depth_;
                return read;
            }
            NodePtr self = type_of(l, n);
            if (!self) return nullptr;
            NodePtr leaf = deep_copy(n);
            leaf->is_dependent = false;
            leaf->resolved_decl = nullptr;
            const Scope* in = l.instance ? class_scope_of(*l.instance) : nullptr;
            const auto* in_instance = in ? in->find_direct(n.text) : nullptr;
            if (in_instance && in_instance->size() == 1) {
                leaf->resolved_decl = in_instance->front();
            }
            return path_to_member(std::move(self), std::move(leaf), n);
        }
        return nullptr;
    }

    void rewrite(NodePtr& slot,
                 const std::unordered_set<std::string_view>& own) {
        if (!slot) return;
        Node& n = *slot;
        if (n.kind == NodeKind::NameRef) {
            if (own.count(n.text)) return;
            if (map_.count(n.text) || packs_.count(n.text)) {
                changed_ = true;
                return;
            }
            if (NodePtr named = enclosing_name(n)) {
                slot = std::move(named);
                changed_ = true;
            }
            return;
        }
        if (n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::LambdaExpr) {
            std::unordered_set<std::string_view> hidden = own;
            ast_helpers::add_parameter_names(n, hidden);
            rewrite_children(n, 0, hidden);
            return;
        }
        if (n.kind == NodeKind::QualifiedName) {
            // Only the first component is looked up here; the arguments
            // of the others are.
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                Node* c = n.children[i].get();
                if (!c) continue;
                if (i == 0 && n.children.size() > 1 && is_primary(*c)) continue;
                if (i == 0) {
                    NodePtr first = std::move(n.children[0]);
                    rewrite(first, own);
                    ChildList rest;
                    if (first->kind == NodeKind::QualifiedName) {
                        for (auto& q : first->children) {
                            rest.push_back(std::move(q));
                        }
                        i = rest.size() - 1;
                    } else {
                        rest.push_back(std::move(first));
                    }
                    for (std::size_t k = 1; k < n.children.size(); ++k) {
                        rest.push_back(std::move(n.children[k]));
                    }
                    n.children = std::move(rest);
                } else if (c->kind == NodeKind::TemplateId
                           && c->children.size() >= 2) {
                    rewrite_children(*c, 1, own);
                }
            }
            return;
        }
        if (n.kind == NodeKind::TemplateId) {
            // `Out<U>` names the template, not the instance; an instance's
            // own copy of the pattern has it as written.
            Node* head = n.children.empty() ? nullptr : n.children[0].get();
            const Declaration* named = nullptr;
            if (head && head->kind == NodeKind::NameRef) {
                for (const EnclosingLevel& l : levels_) {
                    if (!named && head->text == class_name_of(*l.pattern)) {
                        named = template_of(l);
                    }
                }
            }
            if (named && !head->resolved_decl) {
                head->resolved_decl = const_cast<Declaration*>(named);
                changed_ = true;
            }
            rewrite_children(n, named ? 1 : 0, own);
            return;
        }
        rewrite_children(n, 0, own);
    }

    void rewrite_children(Node& n, std::size_t from,
                          const std::unordered_set<std::string_view>& own) {
        for (std::size_t i = from; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            NodePtr c = std::move(n.children[i]);
            rewrite(c, own);
            // erase + insert: `ChildList` caches each child's kind.
            auto at = n.children.erase(n.children.begin()
                                       + static_cast<std::ptrdiff_t>(i));
            n.children.insert(at, std::move(c));
        }
    }

    SymbolTable& st_;
    const Declaration& primary_;
    std::vector<EnclosingLevel> levels_;
    SubstitutionMap map_;
    SubstitutionPackMap packs_;
    std::vector<NodePtr> storage_;
    int alias_depth_ = 0;
    bool mapped_ = false;
    bool changed_ = false;
    bool failed_ = false;
};

// Does `pattern`, the argument list of a specialisation of `primary` or
// one argument of it, name a parameter or a member of a class template
// around `primary`, so that only an instance decides the match? `own`:
// the specialisation's parameters.
bool pattern_names_enclosing(const Declaration& primary, const Node& pattern,
                             const std::unordered_set<std::string_view>& own) {
    const Declaration* cls = class_of_scope(primary.owning_scope);
    if (!cls) return false;
    std::vector<const Scope*> scopes;
    std::vector<std::string_view> classes;
    bool in_template = false;
    for (; cls; cls = class_of_scope(cls->owning_scope)) {
        in_template = in_template || cls->is_template
            || cls->template_decl_node || cls->specialization_of;
        classes.push_back(class_name_of(*cls));
        if (const Scope* s = class_scope_of(*cls)) {
            scopes.push_back(s);
            if (s->parent && s->parent->kind == ScopeKind::TemplateParams) {
                scopes.push_back(s->parent);
            }
        }
    }
    if (!in_template) return false;
    std::function<bool(const Node&)> names = [&](const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef) {
            if (own.count(n.text)) return false;
            if (std::find(classes.begin(), classes.end(), n.text)
                != classes.end()) {
                return true;
            }
            if (n.resolved_decl) {
                return std::find(scopes.begin(), scopes.end(),
                                 n.resolved_decl->owning_scope) != scopes.end();
            }
            for (const Scope* s : scopes) {
                const auto* found = s->find_direct(n.text);
                if (found && !found->empty()) return true;
            }
            return false;
        }
        if (n.kind == NodeKind::QualifiedName) {
            return !n.children.empty() && n.children[0] && names(*n.children[0]);
        }
        for (const auto& c : n.children) {
            if (c && names(*c)) return true;
        }
        return false;
    };
    return names(pattern);
}

// `pattern_names_enclosing` for the pattern of `spec` as it is matched: a
// default of `primary` that completes it may name the enclosing class too
// (`template <class T> struct S<T>` of `template <class, class = O> struct S`).
bool specialization_names_enclosing(const Declaration& primary, const Declaration& spec) {
    if (!spec.specialization_args) return false;
    const Node& written = *spec.specialization_args;
    if (pattern_names_enclosing(primary, written, spec_type_params(spec))) return true;
    const Node* const td = primary.template_decl_node;
    const Node* const params = td && !td->children.empty() ? td->children[0].get() : nullptr;
    if (!params || params->kind != NodeKind::TemplateParamList
        || written.children.size() >= params->children.size()
        || std::any_of(written.children.begin(), written.children.end(), [](const NodePtr& a) {
               return a && a->kind == NodeKind::PackExpansion; }))
        return false;
    std::unordered_set<std::string_view> own;
    for (const auto& p : params->children)
        if (const Node* name = p ? ast_helpers::template_param_name_node(*p) : nullptr) own.insert(name->text);
    return std::any_of(params->children.begin() + static_cast<std::ptrdiff_t>(written.children.size()),
                       params->children.end(), [&](const NodePtr& p) {
        const Node* const value = p ? ast_helpers::template_param_default(*p) : nullptr;
        return value && pattern_names_enclosing(primary, *value, own);
    });
}

// A member of a class template, not of an instance of it.
bool is_member_of_template(const Declaration& d) {
    for (const Declaration* c = class_of_scope(d.owning_scope); c;
         c = class_of_scope(c->owning_scope)) {
        if (c->template_decl_node) return true;
        if (is_one_specialization(*c)) return false;
    }
    return false;
}

// The written types of the direct bases of `cls`.
std::vector<const Node*> base_types_of(const Declaration& cls) {
    std::vector<const Node*> out;
    if (!cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl) return out;
    auto add = [&](const Node& spec) {
        if (!spec.children.empty() && spec.children[0]) {
            out.push_back(spec.children[0].get());
        }
    };
    for (const auto& c : cls.ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) add(*c);
        if (c->kind != NodeKind::BaseSpecList) continue;
        for (const auto& b : c->children) {
            if (b && b->kind == NodeKind::BaseSpec) add(*b);
        }
    }
    return out;
}

// The member class, enumeration or alias `In` that every instance of a class
// template declares alike, for a path `Out<int>::In` whose class has no
// instance (yet): the template's own declaration, or that of its base.
const Declaration* member_type_in(const PathComponent& in,
                                   std::string_view name, SymbolTable& st,
                                   int depth) {
    const Declaration* of = in.pin && in.pin->specialization_of
        ? in.pin->specialization_of : in.pin;
    if (depth > 8 || !of || of->kind != DeclKind::Type
        || (of->template_decl_node && !st.specializations_of(of).empty())) {
        return nullptr;
    }
    const Scope* body = class_scope_of(*of);
    const auto* found = body ? body->find_direct(name) : nullptr;
    if (found && !found->empty()) {
        const Declaration* d = found->size() == 1 ? found->front() : nullptr;
        return d && d->kind == DeclKind::Type && d->ast_node ? d : nullptr;
    }
    for (const Node* base : base_types_of(*of)) {
        std::vector<PathComponent> path;
        append_path_components(*base, path);
        if (path.empty()) continue;
        if (const Declaration* d =
                member_type_in(path.back(), name, st, depth + 1)) {
            return d;
        }
    }
    return nullptr;
}
const Declaration* member_type_of_template(const Node& n, SymbolTable& st) {
    std::vector<PathComponent> path;
    append_path_components(n, path);
    return path.size() >= 2
        ? member_type_in(path[path.size() - 2], path.back().name->text, st, 0)
        : nullptr;
}

// Does every name in the type `n` stand for itself: a builtin, a class, an
// enumeration, an instance? An alias no reduction read, or a name nothing
// is known about, may still be any type.
bool names_are_settled(const Node& n, SymbolTable& st) {
    auto children = [&](const Node& of) {
        for (const auto& c : of.children) {
            if (c && !names_are_settled(*c, st)) return false;
        }
        return true;
    };
    switch (n.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::TemplateArgList:
        case NodeKind::FunctionType:
        case NodeKind::ParamList:
            return children(n);
        case NodeKind::ParamDecl:
            return !n.children.empty() && n.children[0]
                   && names_are_settled(*n.children[0], st);
        case NodeKind::IntegerLit:
        case NodeKind::BoolLit:
        case NodeKind::CharLit:
            return true;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            break;
        default:
            return false;
    }
    const Node* leaf = &n;
    while (leaf && leaf->kind != NodeKind::NameRef) {
        if (leaf->kind == NodeKind::TemplateId && leaf->children.size() >= 2) {
            if (leaf->children[1] && !names_are_settled(*leaf->children[1], st)) {
                return false;
            }
            leaf = leaf->children[0].get();
        } else if (leaf->kind == NodeKind::QualifiedName
                   && !leaf->children.empty()) {
            for (std::size_t i = 0; i + 1 < leaf->children.size(); ++i) {
                const Node* q = leaf->children[i].get();
                if (q && q->kind == NodeKind::TemplateId
                    && !names_are_settled(*q, st)) {
                    return false;
                }
            }
            leaf = leaf->children.back().get();
        } else {
            return false;
        }
    }
    if (!leaf) return false;
    const Declaration* d = leaf->resolved_decl;
    if (!d) {
        d = class_declaration_of_type(n, st, nullptr, st.instance_registry());
        if (d && class_name_of(*d) != leaf->text) return false;
        if (!d || is_member_of_template(*d)) {
            d = member_type_of_template(n, st);
            if (d && (d->template_decl_node != nullptr)
                         != (n.kind == NodeKind::TemplateId)) {
                return false;
            }
        }
    }
    return d && d->kind == DeclKind::Type && d->ast_node
           && (d->ast_node->kind == NodeKind::ClassDecl
               || d->ast_node->kind == NodeKind::EnumDecl);
}

// The types measured in `n` as what they name: `sizeof(typename Rc<int>::type)`.
void reduce_measured_types(Node& n, SymbolTable& st) {
    for (NodePtr& c : n.children) {
        if (!c) continue;
        reduce_measured_types(*c, st);
        if (n.kind != NodeKind::SizeofType && n.kind != NodeKind::SizeofExpr) continue;
        reduce_inferred_alias_ids(c, st);
        for (int hop = 0; hop < 16 && c; ++hop) {
            NodePtr reduced = alias_reduce_hook(st)(*c);
            if (!reduced) break;
            c = std::move(reduced);
        }
    }
}

// `n` with its aliases read.
NodePtr read_aliases(const Node& n, SymbolTable& st) {
    NodePtr read = deep_copy(n);
    reduce_inferred_alias_ids(read, st);
    if (!read) return nullptr;
    if (NodePtr reduced = alias_reduce_hook(st)(*read)) read = std::move(reduced);
    return read;
}

EnclosingInstance enclosing_instance_of_type(const Node& type,
                                             const Declaration& primary,
                                             SymbolTable& st, int depth);

// Spell every member class `Out<int>::In` in `n` one way. With an instance
// of `Out<int>` the pin on the member is what the key takes the namespace
// from; without one the path is written out from the global namespace, by
// the class that declares the member. False when some member stays as it is.
bool settle_member_paths(NodePtr& slot, SymbolTable& st, int depth = 0) {
    Node& n = *slot;
    bool all = true;
    for (auto& c : n.children) {
        if (c) all = settle_member_paths(c, st, depth) && all;
    }
    if (n.kind != NodeKind::QualifiedName || n.children.size() < 2) return all;
    Node* leaf = n.children.back().get();
    if (!leaf || leaf->kind != NodeKind::NameRef) return all;
    const Declaration* d =
        class_declaration_of_type(n, st, nullptr, st.instance_registry());
    // An alias no reduction read (`using Self = Out;`) names the class of its
    // target, which says nothing about the arguments.
    const Declaration* alias =
        d && class_name_of(*d) != leaf->text ? member_type_of_template(n, st)
                                             : nullptr;
    if (alias && !alias->template_decl_node
        && ast_helpers::alias_target_of(*alias->ast_node)) {
        d = alias;
    } else if (d && !is_member_of_template(*d)) {
        // A pin on the template's own member is as good as none.
        for (const Declaration* pin : {leaf->resolved_decl, n.resolved_decl}) {
            if (pin && !is_member_of_template(*pin)) return true;
        }
        n.resolved_decl = nullptr;
        if (class_name_of(*d) == leaf->text) {
            leaf->resolved_decl = const_cast<Declaration*>(d);
        }
        return all;
    }
    if (!d) d = member_type_of_template(n, st);
    if (!d || class_name_of(*d) != leaf->text) return false;
    const Node* target =
        d->template_decl_node ? nullptr : ast_helpers::alias_target_of(*d->ast_node);
    // The class that declares it: `C<int>` of `D::K` for `D : C<int>`.
    NodePtr qualifier = deep_copy(n);
    qualifier->children.pop_back();
    if (qualifier->children.size() == 1) {
        qualifier = std::move(qualifier->children[0]);
    }
    const EnclosingInstance in =
        enclosing_instance_of_type(*qualifier, *d, st, 0);
    if (target) {
        // `V<int>::iterator` for `using iterator = iter;` of `V<T>`.
        if (!in || depth > 16) return false;
        EnclosingPatternBinder binder(st, *d, in);
        NodePtr read = binder.applies() ? binder.bind(*target, {}) : nullptr;
        if (!read) {
            if (tree_has_dependent_name_ref(*target)) return false;
            read = deep_copy(*target);
        }
        slot = read_aliases(*read, st);
        return slot && settle_member_paths(slot, st, depth + 1);
    }
    if (in.instance && !d->template_decl_node) {
        const Scope* body = class_scope_of(*in.instance);
        const auto* found = body ? body->find_direct(leaf->text) : nullptr;
        if (!found || found->size() != 1) return false;
        n.resolved_decl = nullptr;
        leaf->resolved_decl = found->front();
        return all;
    }
    const NodePtr in_type = in.instance
        ? semantics::instance_type_node(*in.instance, n, st.instance_registry()) : nullptr;
    const Node* declaring = in.instance ? in_type.get() : in.written.get();
    if (!declaring) return false;
    std::vector<PathComponent> path;
    append_path_components(*declaring, path);
    std::size_t first = 0;
    while (first < path.size() && !path[first].args) ++first;
    if (first == path.size() || !path[first].pin) return false;
    const Declaration* outer = path[first].pin;
    if (outer->specialization_of) outer = outer->specialization_of;
    if (!outer->template_decl_node || class_of_scope(outer->owning_scope)) {
        return false;
    }
    std::vector<NodePtr> names;
    for (const Scope* s = outer->owning_scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Namespace || !s->owning_decl) continue;
        names.push_back(node_at(NodeKind::NameRef, n));
        names.back()->text = s->owning_decl->name;
    }
    std::reverse(names.begin(), names.end());
    for (std::size_t i = first; i < path.size(); ++i) {
        NodePtr name = deep_copy(*path[i].name);
        name->resolved_decl =
            i == first ? const_cast<Declaration*>(outer) : nullptr;
        if (path[i].args) {
            NodePtr tid = node_at(NodeKind::TemplateId, n);
            tid->children.push_back(std::move(name));
            tid->children.push_back(deep_copy(*path[i].args));
            name = std::move(tid);
        }
        names.push_back(std::move(name));
    }
    names.push_back(deep_copy(*leaf));
    names.back()->resolved_decl = nullptr;
    NodePtr flat = node_at(NodeKind::QualifiedName, n);
    for (NodePtr& name : names) flat->children.push_back(std::move(name));
    slot = std::move(flat);
    return all;
}

// A type / value `n` as the registry keys it, its member aliases read:
// `key` is empty when it has none or still names a template parameter.
// `settled`: no name in it may turn out to be another type yet.
// Is a class template named without arguments in `n`? The target of
// `using Self = Out;` read out of an instance of `Out<T>` is that: its
// arguments are lost.
bool names_bare_class_template(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Declaration* d = n.resolved_decl;
        return d && d->kind == DeclKind::Type && d->template_decl_node
            && !d->specialization_of && !d->specialization_args;
    }
    // A name with arguments after it, or a class in front of a member.
    const std::size_t heads = n.kind == NodeKind::TemplateId ? 1
        : n.kind == NodeKind::QualifiedName && !n.children.empty()
            ? n.children.size() - 1 : 0;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* c = n.children[i].get();
        if (!c || (i < heads && c->kind == NodeKind::NameRef)) continue;
        if (i < heads && c->kind == NodeKind::QualifiedName) {
            for (const auto& q : c->children) {
                if (q && q->kind != NodeKind::NameRef
                    && names_bare_class_template(*q)) {
                    return true;
                }
            }
            continue;
        }
        if (names_bare_class_template(*c)) return true;
    }
    return false;
}

// Write out each alias of a namespace in the type `slot`:
// `std::integral_constant<bool, true>` for `std::true_type`.
void write_out_namespace_aliases(NodePtr& slot, SymbolTable& st, int depth = 0) {
    if (!slot || depth > 16) return;
    if (slot->kind == NodeKind::NameRef || slot->kind == NodeKind::QualifiedName) {
        const Declaration* d = pinned_decl(*slot);
        if (!d || d->kind != DeclKind::Type || d->template_decl_node || !d->ast_node || !d->owning_scope
            || (d->owning_scope->kind != ScopeKind::Namespace && d->owning_scope->kind != ScopeKind::Global)) return;
        const Node* target = ast_helpers::alias_target_of(*d->ast_node);
        if (!target || tree_has_dependent_name_ref(*target)) return;
        slot = read_aliases(*target, st);
        return write_out_namespace_aliases(slot, st, depth + 1);
    }
    for (NodePtr& c : slot->children) write_out_namespace_aliases(c, st, depth);
}

struct BoundArgument {
    std::string key;
    bool settled = false;
    NodePtr type;   // as spelled in `key`
};
BoundArgument bound_argument(const Node& n, SymbolTable& st) {
    BoundArgument out;
    if (tree_has_dependent_name_ref(n)) return out;
    const long undecided = undecided_alias_pick_count();
    NodePtr read = read_aliases(n, st);
    if (!read) return out;
    if (names_bare_class_template(*read)) read = deep_copy(n);
    const bool spelled_out = settle_member_paths(read, st);
    if (!read) return out;
    if (!canonical::spell(*read, canonical::registry_key(st.target_info()),
                          out.key, canonical::Pos::Arg)
        || out.key.find("<expr>") != std::string::npos) {
        out.key.clear();
        return out;
    }
    const bool decided = undecided_alias_pick_count() == undecided;
    out.settled = decided && spelled_out && names_are_settled(*read, st);
    if (decided && !out.settled) {
        NodePtr full = read_aliases(n, st);
        write_out_namespace_aliases(full, st);
        std::string key;
        if (full && settle_member_paths(full, st)
            && canonical::spell(*full, canonical::registry_key(st.target_info()), key, canonical::Pos::Arg)
            && key == out.key && undecided_alias_pick_count() == undecided && names_are_settled(*full, st)) {
            out.settled = true;
            read = std::move(full);
        }
    }
    out.type = std::move(read);
    return out;
}

// What kind of type `n` is whatever its template parameters are. `cls`: the
// class or enumeration, a member of a class template by the template's own
// declaration.
enum class TypeShape {
    Unknown, Builtin, Pointer, LvalueReference, RvalueReference, Array,
    Function, MemberPointer, Class,
};
TypeShape shape_of(const Node& n, SymbolTable& st, const Declaration*& cls) {
    switch (n.kind) {
        case NodeKind::BuiltinType: return TypeShape::Builtin;
        case NodeKind::PointerType: return TypeShape::Pointer;
        case NodeKind::ReferenceType:
            return n.punct_id == PunctuatorId::Amp ? TypeShape::LvalueReference
                : n.punct_id == PunctuatorId::LogicalAnd
                    ? TypeShape::RvalueReference : TypeShape::Unknown;
        case NodeKind::ArrayType: return TypeShape::Array;
        case NodeKind::FunctionType: return TypeShape::Function;
        case NodeKind::MemberPointerType: return TypeShape::MemberPointer;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId: break;
        default: return TypeShape::Unknown;
    }
    std::vector<PathComponent> path;
    append_path_components(n, path);
    if (path.empty()) return TypeShape::Unknown;
    const Declaration* d = path.back().pin;
    if (path.size() >= 2 && (!d || is_member_of_template(*d))) {
        d = member_type_of_template(n, st);
    }
    if (!d) return TypeShape::Unknown;
    if (d->specialization_of) d = d->specialization_of;
    if (d->kind != DeclKind::Type || !d->ast_node
        || (d->ast_node->kind != NodeKind::ClassDecl
            && d->ast_node->kind != NodeKind::EnumDecl)
        || (d->template_decl_node != nullptr) != (path.back().args != nullptr)) {
        return TypeShape::Unknown;
    }
    cls = d;
    return TypeShape::Class;
}

// Are `a` and `b` different types for every value of the template
// parameters in them?
bool never_the_same_type(const Node& a, const Node& b, SymbolTable& st) {
    const Node* x = &a;
    const Node* y = &b;
    while (x->kind == NodeKind::QualifiedType && !x->children.empty()
           && x->children[0]) {
        x = x->children[0].get();
    }
    while (y->kind == NodeKind::QualifiedType && !y->children.empty()
           && y->children[0]) {
        y = y->children[0].get();
    }
    // `B<char>` as the instance `A<int>` has it: `A<int>::B<char>`.
    NodePtr written_x;
    NodePtr written_y;
    auto write_out = [&](const Node*& n, NodePtr& home) {
        const Node* name = n->kind == NodeKind::TemplateId && !n->children.empty()
            ? n->children[0].get() : nullptr;
        if (!name || name->kind != NodeKind::NameRef || !name->resolved_decl) {
            return;
        }
        const Declaration* outer =
            class_of_scope(name->resolved_decl->owning_scope);
        if (!outer || !outer->specialization_of) return;
        NodePtr qualifier =
            semantics::instance_type_node(*outer, *n, st.instance_registry());
        if (!qualifier) return;
        home = deep_copy(*n);
        home->children[0] =
            path_to_member(std::move(qualifier), deep_copy(*name), *n);
        n = home.get();
    };
    write_out(x, written_x);
    write_out(y, written_y);
    const Declaration* cx = nullptr;
    const Declaration* cy = nullptr;
    const TypeShape sx = shape_of(*x, st, cx);
    const TypeShape sy = shape_of(*y, st, cy);
    if (sx == TypeShape::Unknown || sy == TypeShape::Unknown) return false;
    if (sx != sy) return true;
    if (sx == TypeShape::Class) {
        // The member of an instance and of its template are two
        // declarations of one name.
        if (cx->name != cy->name
            || (class_of_scope(cx->owning_scope) == nullptr)
                   != (class_of_scope(cy->owning_scope) == nullptr)) {
            return true;
        }
        // Two specialisations of one template, or members of such.
        std::vector<PathComponent> px;
        std::vector<PathComponent> py;
        append_path_components(*x, px);
        append_path_components(*y, py);
        while (!px.empty() && !py.empty()
               && px.back().name->text == py.back().name->text) {
            const Node* ax = px.back().args;
            const Node* ay = py.back().args;
            if (!ax != !ay) return false;
            px.pop_back();
            py.pop_back();
            if (!ax) continue;
            for (std::size_t i = 0;
                 i < std::min(ax->children.size(), ay->children.size()); ++i) {
                const Node* tx = ax->children[i].get();
                const Node* ty = ay->children[i].get();
                if (!tx || !ty || tx->kind == NodeKind::PackExpansion
                    || ty->kind == NodeKind::PackExpansion) {
                    break;
                }
                if (never_the_same_type(*tx, *ty, st)) return true;
            }
        }
        return false;
    }
    if (sx == TypeShape::Builtin) {
        const BoundArgument kx = bound_argument(*x, st);
        const BoundArgument ky = bound_argument(*y, st);
        return !kx.key.empty() && !ky.key.empty() && kx.key != ky.key;
    }
    return (sx == TypeShape::Pointer || sx == TypeShape::LvalueReference
            || sx == TypeShape::RvalueReference)
        && !x->children.empty() && x->children[0] && !y->children.empty()
        && y->children[0]
        && never_the_same_type(*x->children[0], *y->children[0], st);
}

NodePtr argument_with_values(SymbolTable& st, const Declaration& primary,
                             const std::vector<const Node*>& requested,
                             const Node& arg, std::size_t at, bool* own_value) {
    const Node* const params = parameter_list_of(primary);
    if (!params) return nullptr;
    Node id;
    id.kind = NodeKind::TemplateId;
    id.children.push_back(node_at(NodeKind::NameRef, arg));
    id.children[0]->text = primary.name;
    id.children[0]->resolved_decl = &primary;
    id.children.push_back(node_at(NodeKind::TemplateArgList, arg));
    auto& list = id.children[1]->children;
    for (std::size_t k = 0; k < requested.size(); ++k) {
        if (!requested[k]) return nullptr;
        list.push_back(deep_copy(k == at ? arg : *requested[k]));
    }
    bool computed = true;
    if (!g_argument_values) {
        semantics::evaluate_nttp_args_for_key_in(id, st);
        (void)fold_member_for_auto_parameter(id, at, st);
        if (list.size() == requested.size()) semantics::evaluate_array_bounds_in(*list[at], st);
    } else {
        const ArgumentValuesAnswer answer = (*g_argument_values)(*id.children[1], *params);
        if (own_value) *own_value = *own_value || answer == ArgumentValuesAnswer::InProgress;
        if (answer == ArgumentValuesAnswer::InProgress) return nullptr;
        computed = answer == ArgumentValuesAnswer::Computed;
        if (!computed && at < list.size()) list[at] = deep_copy(arg);
    }
    semantics::fold_template_arg_constants(id, st);   // `sizeof(Bx<C>)`, `int[sizeof(Bx<C>)]`
    if (list.size() != requested.size()) return nullptr;
    if (!names_are_settled(*list[at], st)) {
        reduce_measured_types(*list[at], st);
        semantics::fold_template_arg_constants(id, st);
        if (!computed && !names_are_settled(*list[at], st)) return nullptr;
    }
    return std::move(list[at]);
}

// Does the pattern hold a template parameter only where deduction does not
// read it ([temp.deduct.type]/5): in front of `::`, in a `decltype`, in an
// expression, in an argument of an alias template?
bool pattern_is_non_deduced(const Node& n) {
    if (n.kind == NodeKind::QualifiedName) return true;
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Declaration* d = pinned_decl(*n.children[0]);
        return d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl;
    }
    if (n.kind == NodeKind::PointerType || n.kind == NodeKind::ReferenceType
        || n.kind == NodeKind::QualifiedType || n.kind == NodeKind::ArrayType) {
        return !n.children.empty() && n.children[0] && pattern_is_non_deduced(*n.children[0]);
    }
    return n.kind == NodeKind::DecltypeExpr;
}

// Is there such a type in `n`?
bool holds_non_deduced(const Node& n) {
    return pattern_is_non_deduced(n)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_non_deduced(*c); });
}

// `void_t<X...>`: what an alias template names whatever its arguments are.
const Node* target_of_constant_alias(const Node& n) {
    if (n.kind != NodeKind::TemplateId || n.children.empty() || !n.children[0]) return nullptr;
    const Declaration* d = pinned_decl(*n.children[0]);
    if (!d || !d->ast_node || !d->template_decl_node
        || d->ast_node->kind != NodeKind::UsingAliasDecl) return nullptr;
    const Node* target = ast_helpers::alias_target_of(*d->ast_node);
    return target && !tree_has_dependent_name_ref(*target)
        && !mentions_any_name(*target, spec_type_params(*d)) ? target : nullptr;
}

// [temp.deduct.type]/2: an argument of the specialisation that deduces
// nothing, written or a default of the primary, names one type (value) once
// the parameters are known, and it is the one asked for: `Box<X*, typename
// Tr<X*>::pol>` is no match for `Box<int*, A>` where `Tr<int*>::pol` is `B`.
// A default must be proven the same; an argument the specialisation wrote is
// refused only where both are known and differ. `bound`: the arguments as the
// enclosing instance has them, `Id<T>` for `O<T>`; empty when that decided nothing.
// `proven`: each of them is the one asked for.
bool non_deduced_argument_differs(SymbolTable& st, const Declaration& primary,
                                  const Declaration& spec,
                                  const std::vector<const Node*>& requested,
                                  const SpecMatch& m,
                                  const std::vector<const Node*>& bound, bool& proven) {
    proven = false;
    if (!spec.template_decl_node || !spec.specialization_args) return false;
    const UndecidedAliasPicksApart apart;
    const target::TargetInfo& ti = st.target_info();
    const Node& params = *primary.template_decl_node->children[0];
    std::vector<NodePtr> storage;
    const std::vector<const Node*> args = !bound.empty() ? bound
        : completed_spec_args(primary, spec, requested.size(), storage, ti);
    const auto own = spec_type_params(spec);
    // Asked about parameters of an enclosing template: no answer yet.
    bool dependent = false;
    for (const Node* r : requested) dependent = dependent || (r && tree_has_dependent_name_ref(*r));
    bool open = false;   // Something was left undecided.
    // Is `given` the argument asked for at `at`, as an explicit specialisation
    // with it would be matched?
    const auto same = [&](const Node& given, std::size_t at) {
        if (types_equal_with_identity(given, *requested[at], ti)) return true;
        std::vector<const Node*> list = requested;
        NodePtr filled = fill_defaulted_args(given, ti);
        list[at] = filled ? filled.get() : &given;
        SpecMatch as_explicit;
        const long wildcards = strict_wildcard_accept_count();
        if (try_match_spec_list(st, spec, list, requested, as_explicit, primary, /*concrete=*/true)) {
            open = open || strict_wildcard_accept_count() != wildcards;
            return true;
        }
        // `typename Ot<int*>::In`: one path, one key.
        if (binds_non_type_parameter(primary.template_decl_node, at)) return false;
        const BoundArgument has = bound_argument(*list[at], st);
        return !has.key.empty() && has.key == bound_argument(*requested[at], st).key;
    };
    // The argument with every value in it computed; `own_value`: that needs the
    // specialisation being picked.
    bool own_value = false;
    const auto evaluated = [&](const Node& has, std::size_t at) {
        const NodePtr full = fill_defaulted_args(has, ti);   // `Df<Bx<int>>` with `int N = sizeof(T)`
        return argument_with_values(st, primary, requested, full ? *full : has, at, &own_value);
    };
    for (std::size_t i = 0; i < args.size() && i < requested.size(); ++i) {
        if (!args[i] || args[i]->kind == NodeKind::PackExpansion) {
            for (std::size_t k = i; k < args.size(); ++k) open = open || !args[k] || holds_non_deduced(*args[k]);
            break;
        }
        if (!requested[i] || !mentions_any_name(*args[i], own)) {
            open = open || !requested[i] || (holds_non_deduced(*args[i]) && !same(*args[i], i));
            continue;
        }
        const bool value = binds_non_type_parameter(primary.template_decl_node, i);
        const bool filled = i >= spec.specialization_args->children.size();
        const bool must_prove = filled || is_value_expression(*args[i])
            || std::find(m.values_not_compared.begin(), m.values_not_compared.end(), i) != m.values_not_compared.end();
        if (args[i]->kind == NodeKind::NameRef
            || (!must_prove && !value && !holds_non_deduced(*args[i])   // `Box<typename Q<T>::type>`, `int[sizeof(T)]`
                && !holds_computed_value(*args[i], own))) continue;
        if (tree_has_dependent_name_ref(*requested[i])) {
            if (is_value_expression(*args[i])) return true;
            open = true;
            continue;
        }
        if (const Node* named = target_of_constant_alias(*args[i])) {
            if (same(*named, i)) continue;
            if (must_prove) return true;
        } else if (dependent) {
            if (must_prove) return true;
            open = true;
            continue;
        }
        const SubstitutionResult sub = substitute(*args[i], m.spec_mapping, m.spec_pack_mapping, ti);
        if (!sub.ok || !sub.tree) {
            if (must_prove) return true;
            open = true;
            continue;
        }
        if (same(*sub.tree, i)) continue;
        const NodePtr computed = evaluated(*sub.tree, i);
        // A value that needs itself is none: the primary, as for any cycle.
        if (own_value) return true;
        if (computed && same(*computed, i)) continue;
        if (must_prove && !value) {
            // `typename Et<int*>::type` with `using type = Ti<n + 1>`: the value
            // stands in what the member names.
            const NodePtr named = member_alias_type_as_written(*sub.tree, st);
            const NodePtr known = named ? evaluated(*named, i) : nullptr;
            const NodePtr asked = known ? evaluated(*requested[i], i) : nullptr;
            if (own_value) return true;
            if (known && (same(*known, i)
                          || (asked && types_equal_with_identity(*known, *asked, ti)))) continue;
        }
        // The value may wait for a class: `sizeof(Bx<int>)`.
        const auto ask_for_classes = [&] {
            const NodePtr full = fill_defaulted_args(*sub.tree, ti);
            request_measured_classes(full ? *full : *sub.tree, st);
        };
        if (must_prove) {
            ask_for_classes();
            return true;
        }
        if (value) {
            const auto literal = [](const Node* n) -> std::optional<long long> {
                if (n && n->kind == NodeKind::BoolLit) return n->keyword_id == KeywordId::True;
                if (n && (n->kind == NodeKind::IntegerLit || n->kind == NodeKind::CharLit)) return n->int_value;
                return std::nullopt;
            };
            const std::optional<long long> is = literal(computed.get());
            const std::optional<long long> asked = literal(requested[i]);
            if (is && asked && *is != *asked) return true;
            open = open || !is || !asked;
            if (!is) ask_for_classes();
            continue;
        }
        open = true;
        const BoundArgument wants = bound_argument(*requested[i], st);
        if (wants.key.empty()) continue;
        const auto differs = [&](const Node& t) {
            NodePtr full = fill_defaulted_args(t, ti);
            const BoundArgument has = bound_argument(full ? *full : t, st);
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: argument %zu is `%s`%s, asked for `%s`%s\n", i, has.key.c_str(),
                             has.settled ? "" : " (unsettled)", wants.key.c_str(), wants.settled ? "" : " (unsettled)");
            }
            // `EI<false>::type` names nothing: no type to compare.
            if (has.key.empty() || has.key == wants.key
                || ast_helpers::peel_cv(has.type.get())->kind == NodeKind::QualifiedName) return false;
            return (has.settled && wants.settled) || never_the_same_type(*has.type, *wants.type, st);
        };
        if (differs(*sub.tree) || (computed && differs(*computed))) return true;
        ask_for_classes();
    }
    proven = !open;
    return false;
}

enum class BoundMatch {
    NotBound,   // the pattern as written decides, as for any other class
    Match,
    Mismatch,   // two known types that differ
    Waits,      // depends on the template arguments of the enclosing class
};

// Match `spec`, a specialisation of the member template `primary`,
// against `requested` with its pattern bound to the enclosing instance.
// Only a proven answer replaces the one the written pattern gives: every
// bound argument is compared with the requested one by the key both have.
// `patterns`: the arguments it was matched as.
BoundMatch match_bound_spec(SymbolTable& st, const Declaration& primary,
                            const Declaration& spec,
                            const std::vector<const Node*>& requested,
                            const EnclosingInstance& enclosing,
                            SpecMatch& out, std::vector<const Node*>& patterns) {
    std::vector<NodePtr> filled_defaults;
    std::vector<const Node*> args =
        completed_spec_args(primary, spec, requested.size(), filled_defaults,
                            st.target_info());
    std::size_t pack_at = args.size();
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i]) return BoundMatch::NotBound;
        if (args[i]->kind == NodeKind::PackExpansion && pack_at == args.size()) {
            pack_at = i;
        }
    }
    if (pack_at == args.size() ? args.size() != requested.size()
                               : requested.size() + 1 < args.size()) {
        return BoundMatch::NotBound;
    }
    const Node* params = nullptr;
    if (primary.template_decl_node && !primary.template_decl_node->children.empty()
        && primary.template_decl_node->children[0]
        && primary.template_decl_node->children[0]->kind
               == NodeKind::TemplateParamList) {
        params = primary.template_decl_node->children[0].get();
    }
    const auto own = spec_type_params(spec);
    const target::TargetInfo& ti = st.target_info();
    EnclosingPatternBinder binder(st, primary, enclosing);
    if (g_dbg_spec) {
        std::fprintf(stderr, "spec-match: %s within %s%s\n",
                     std::string(primary.name).c_str(),
                     enclosing.instance
                         ? std::string(enclosing.instance->name).c_str()
                         : enclosing.dependent ? "a dependent class"
                                               : "a class with no instance",
                     binder.applies() ? "" : ": not its instance");
    }
    if (!binder.applies()) return BoundMatch::NotBound;
    std::vector<const Node*> asked = requested;
    SpecMatch m;
    auto keep = [&](NodePtr n) -> const Node* {
        m.mapping_storage.push_back(std::move(n));
        return m.mapping_storage.back().get();
    };
    struct Deduced {
        const Node* pattern;
        const Node* arg;
    };
    std::vector<Deduced> deduced;
    bool any = false;
    bool mismatch = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        NodePtr bound = binder.bind(*args[i], own);
        if (!bound) {
            // The instance's own copy has its arguments written out
            // already (`typename Out<int>::In*`, `Box<int>::node`).
            if (!enclosing.instance
                || class_of_scope(primary.owning_scope) != enclosing.instance
                || mentions_any_name(*args[i], own)) {
                continue;
            }
            bound = deep_copy(*args[i]);
        }
        any = true;
        if (NodePtr filled = fill_defaulted_args(*bound, ti, &own)) {
            bound = std::move(filled);
        }
        if (args[i]->kind == NodeKind::PackExpansion) {
            args[i] = keep(std::move(bound));
            continue;
        }
        const std::size_t at =
            i < pack_at ? i : requested.size() - (args.size() - i);
        if (NodePtr filled = fill_defaulted_args(*requested[at], ti)) {
            asked[at] = keep(std::move(filled));
        }
        const Node* pattern = keep(std::move(bound));
        args[i] = pattern;
        // The matcher compares values itself, by type and value.
        if (binds_non_type_parameter(primary.template_decl_node, at)) continue;
        if (enclosing.dependent) {
            const NodePtr is = read_aliases(*asked[at], st);
            const NodePtr pat = read_aliases(*pattern, st);
            mismatch = mismatch
                || (is && pat && never_the_same_type(*pat, *is, st));
            continue;
        }
        if (mentions_any_name(*pattern, own)) {
            deduced.push_back({pattern, asked[at]});
            continue;
        }
        const BoundArgument has = bound_argument(*pattern, st);
        const BoundArgument wants = bound_argument(*asked[at], st);
        if (g_dbg_spec) {
            std::fprintf(stderr, "spec-match: bound argument `%s`%s, requested `%s`%s\n",
                         has.key.c_str(), has.settled ? "" : " (unsettled)",
                         wants.key.c_str(), wants.settled ? "" : " (unsettled)");
        }
        if (has.key.empty() || wants.key.empty()) return BoundMatch::NotBound;
        if (has.key != wants.key) {
            if (!(has.settled && wants.settled)
                && !never_the_same_type(*has.type, *wants.type, st)) {
                return BoundMatch::NotBound;
            }
            mismatch = true;
        } else {
            args[i] = asked[at];
        }
    }
    if (!any) return BoundMatch::NotBound;
    if (mismatch) return BoundMatch::Mismatch;
    if (enclosing.dependent) return BoundMatch::Waits;
    if (!try_match_spec_list(st, spec, args, asked, m, primary)) {
        return BoundMatch::NotBound;
    }
    for (const Deduced& d : deduced) {
        const SubstitutionResult sub =
            substitute(*d.pattern, m.spec_mapping, m.spec_pack_mapping, ti);
        if (!sub.ok || !sub.tree) return BoundMatch::NotBound;
        NodePtr filled = fill_defaulted_args(*sub.tree, ti);
        const BoundArgument has =
            bound_argument(filled ? *filled : *sub.tree, st);
        const BoundArgument wants = bound_argument(*d.arg, st);
        if (has.key.empty() || wants.key.empty()) return BoundMatch::NotBound;
        if (has.key != wants.key) {
            return (has.settled && wants.settled)
                    || never_the_same_type(*has.type, *wants.type, st)
                ? BoundMatch::Mismatch : BoundMatch::NotBound;
        }
    }
    for (NodePtr& n : filled_defaults) m.mapping_storage.push_back(std::move(n));
    patterns = std::move(args);
    out = std::move(m);
    return BoundMatch::Match;
}

}  // namespace

ArgumentValuesScope::ArgumentValuesScope(const ArgumentValues& f) : saved_(g_argument_values) {
    g_argument_values = &f;
}
ArgumentValuesScope::~ArgumentValuesScope() { g_argument_values = saved_; }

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

// `typename Id<const int>::type`: the type `const int` that the name stands for. Null where it stands for another one.
static NodePtr cv_type_behind_name(const Node& name, SymbolTable& st) {
    NodePtr at;
    for (int hop = 0; hop < 16; ++hop) {
        const Node& n = at ? *at : name;
        if (n.kind == NodeKind::QualifiedType) return at;
        if ((n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName && n.kind != NodeKind::TemplateId)
            || tree_has_dependent_name_ref(n)) return nullptr;
        const long guesses = undecided_alias_pick_count();
        NodePtr next = alias_reduce_hook(st)(n);
        const Node* const target = next ? nullptr : canonical::peel_alias_target(n);
        if (undecided_alias_pick_count() != guesses || (!next && (!target || target == &n))) return nullptr;
        at = next ? std::move(next) : deep_copy(*target);
    }
    return nullptr;
}

// `const A3` with `using A3 = int[3]` is `const int[3]`, an array of `const int`
// ([basic.type.qualifier]/3), and is matched as that; `C[3]` with `using C = const int` too. Null for any other type.
static NodePtr array_with_element_cv(const Node& t, SymbolTable& st) {
    if (t.kind == NodeKind::ArrayType) {
        std::size_t dimensions = 0;
        const Node* element = &t;
        for (; element && element->kind == NodeKind::ArrayType && !element->children.empty(); ++dimensions)
            element = element->children[0].get();
        NodePtr qualified = element && element->kind != NodeKind::ArrayType ? cv_type_behind_name(*element, st) : nullptr;
        if (!qualified) return nullptr;
        NodePtr array = deep_copy(t);
        NodePtr* slot = &array;
        while (dimensions-- > 0) slot = &(*slot)->children[0];
        *slot = std::move(qualified);
        return array;
    }
    if (t.kind != NodeKind::QualifiedType) return nullptr;
    const Node* inner = ast_helpers::peel_cv(&t);
    inner = inner ? peel_type_alias_chain(inner, st, &st.root(), st.instance_registry()) : nullptr;
    if (!inner || inner->kind != NodeKind::ArrayType) return nullptr;
    NodePtr array = deep_copy(*inner);
    NodePtr* slot = &array;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) slot = &(*slot)->children[0];
    for (const Node* q = &t; q && q->kind == NodeKind::QualifiedType;
         q = q->children.empty() ? nullptr : q->children[0].get()) {
        auto qualified = std::make_unique<Node>();
        qualified->kind = NodeKind::QualifiedType;
        qualified->keyword_id = q->keyword_id;
        qualified->start_loc = q->start_loc;
        qualified->end_loc = q->end_loc;
        qualified->children.push_back(std::move(*slot));
        *slot = std::move(qualified);
    }
    return array;
}

static bool is_undefined_explicit_specialization(const Declaration& spec) {
    return is_explicit_specialization(spec) && spec.kind == DeclKind::Type
        && spec.ast_node && !semantics::class_body_of(&spec);
}

SpecMatch select_specialization(SymbolTable& st,
                                 const Declaration& primary,
                                 const std::vector<const Node*>& requested_args,
                                 const EnclosingInstance& through) {
    SpecMatch none;
    const auto& specs = st.specializations_of(&primary);
    if (!specs.empty()) {
        std::vector<const Node*> args = requested_args;
        std::vector<NodePtr> denoted;
        for (const Node*& a : args) {
            NodePtr type = a ? array_with_element_cv(*a, st) : nullptr;
            if (!type && a) type = collapsed_reference_argument(*a, st);
            if (!type) continue;
            a = type.get();
            denoted.push_back(std::move(type));
        }
        if (!denoted.empty()) {
            SpecMatch out = select_specialization(st, primary, args, through);
            for (NodePtr& type : denoted) out.mapping_storage.push_back(std::move(type));
            return out;
        }
    }
    if (g_dbg_spec) {
        std::fprintf(stderr, "spec-match: select for %s: %zu specs, %zu requested\n",
                     std::string(primary.name).c_str(), specs.size(), requested_args.size());
    }
    if (specs.empty()) return none;
    // `tr<decltype(r.begin())>` where the type of `r` is still a parameter: `T*` may take it, or `T`.
    if (std::any_of(requested_args.begin(), requested_args.end(), [&](const Node* a) {
            return a && a->kind == NodeKind::DecltypeExpr && semantics::RequirementParameters::named_in(*a)
                && has_untyped_decltype(*a, st, &st.root()); })) {
        none.undecided = true;
        return none;
    }
    const Declaration* owner = class_of_scope(primary.owning_scope);
    const bool in_class = owner != nullptr;
    EnclosingInstance enclosing = through;
    if (!enclosing && owner && is_one_specialization(*owner)) {
        enclosing.instance = owner;
    }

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
    bool waits_for_a_class = false;   // or for a call that the backend has the value of
    const semantics::AsksTheBackend asks;
    const long calls_left = semantics::calls_left_to_the_backend();
    for (Declaration* spec : specs) {
        const bool of_enclosing = in_class && enclosing
            && spec->specialization_args
            && (owner == enclosing.instance
                || specialization_names_enclosing(primary, *spec));
        Candidate cand;
        cand.spec = spec;
        bool undecided = false, proven = false;
        const long wildcards_before = strict_wildcard_accept_count();
        std::vector<const Node*> patterns;
        const BoundMatch bound = of_enclosing
            ? match_bound_spec(st, primary, *spec, requested_args, enclosing,
                               cand.match, patterns)
            : BoundMatch::NotBound;
        if (bound == BoundMatch::Mismatch) continue;
        if (bound == BoundMatch::Waits) {
            none.needs_enclosing = true;
            return none;
        }
        const auto differs = [&] {
            const long asked = class_requests_waited_for();
            const bool answer =
                non_deduced_argument_differs(st, primary, *spec, requested_args, cand.match, patterns, proven);
            waits_for_a_class = waits_for_a_class || class_requests_waited_for() != asked;
            return answer;
        };
        if ((bound == BoundMatch::Match
             || try_match_spec(st, primary, *spec, requested_args, cand.match))
            && matched_spec_is_viable(st, primary, *spec, requested_args, cand.match, &undecided)
            && !differs()) {
            kept_undecided = kept_undecided || undecided;
            kept_wildcard = kept_wildcard
                || (!proven && strict_wildcard_accept_count() != wildcards_before);
            matches.push_back(std::move(cand));
        }
    }
    waits_for_a_class = waits_for_a_class || semantics::calls_left_to_the_backend() != calls_left;
    kept_undecided = kept_undecided || waits_for_a_class;
    // `S<T, In<N>>` takes `In<sizeof(C)>` as it is written, `S<T, In<4>>` by its value.
    if (!matches.empty() && matches.size() < specs.size()) {
        bool computes = false;
        for (std::size_t i = 0; i < requested_args.size(); ++i) {
            const Node* const a = requested_args[i];
            if (a && tree_has_dependent_name_ref(*a)) { computes = false; break; }
            computes = computes || (a && holds_value_to_compute(*a, binds_non_type_parameter(primary.template_decl_node, i)));
        }
        SpecMatch by_value;
        bool undecided = false;
        if (computes && semantics::pick_specialization_evaluating_args(st, primary, requested_args, by_value,
                                                                       &undecided, &enclosing)) return by_value;
        kept_undecided = kept_undecided || undecided;
    }
    if (g_member_alias_proofs_on && kept_wildcard && g_member_alias_proof_cuts != cuts_before) {
        struct ArmOff {
            ArmOff() { g_member_alias_proofs_on = false; }
            ~ArmOff() { g_member_alias_proofs_on = true; }
        } off;
        return select_specialization(st, primary, requested_args, enclosing);
    }
    // Two specialisations without parameters that match the same arguments are one
    // ([temp.expl.spec]/1): `template <> struct S<f(0)>;` is defined by
    // `template <> struct S<5> { … };`.
    for (std::size_t i = matches.size(); matches.size() > 1 && i-- > 0;) {
        if (!is_undefined_explicit_specialization(*matches[i].spec)) continue;
        for (std::size_t j = 0; j < matches.size(); ++j) {
            if (j == i || !is_explicit_specialization(*matches[j].spec)) continue;
            matches.erase(matches.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    if (matches.empty()) {
        // #2171 — evaluate first (specialize.h): the pick on the
        // VALUES, through the ONE evaluate-first pick of #2058
        // (fold_variable_templates.h) — its trust / cut / cycle rules.
        SpecMatch again;
        bool undecided = false;
        if (semantics::pick_specialization_evaluating_args(
                st, primary, requested_args, again, &undecided,
                &enclosing)) {
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: evaluated a non-type "
                             "argument of %s, picking again\n",
                             std::string(primary.name).c_str());
            }
            return again;
        }
        none.undecided = undecided;   // #2172 — see SpecMatch
        none.constraint_undecided = waits_for_a_class;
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
        // A value none of the parameters is in was matched because it is the
        // one asked for, whatever its expression: `S<'a' - 96, Bx<T>>` and
        // `S<sizeof(C) == 4, T>` differ in the second argument only.
        auto& patterns = spec_args_cache[i];
        const std::size_t pack = static_cast<std::size_t>(
            std::find_if(patterns.begin(), patterns.end(), [](const Node* p) {
                return !p || p->kind == NodeKind::PackExpansion; }) - patterns.begin());
        for (std::size_t k = 0; k < patterns.size(); ++k) {
            if (k == pack || !patterns[k] || patterns[k]->kind == NodeKind::PackExpansion) continue;
            const std::size_t at = k < pack ? k : requested_args.size() - (patterns.size() - k);
            if (at < requested_args.size() && requested_args[at]
                && binds_non_type_parameter(primary.template_decl_node, at)
                && !mentions_any_name(*patterns[k], spec_tp_cache[i])) patterns[k] = requested_args[at];
        }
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
    // does (overload_candidates.cpp): both sides then name the same use-site
    // arguments, and an unconstrained side is the trivially-true form,
    // so "constrained beats unconstrained" needs no special case.
    std::vector<AssociatedConstraints> constraint_cache(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
        constraint_cache[i] = spec_associated_constraints(*matches[i].spec);
    }
    const auto parameters = [&](std::size_t i) {
        const Node* const td = matches[i].spec->template_decl_node;
        return td && !td->children.empty() ? td->children[0].get() : nullptr;
    };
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
            matches[i].spec->owning_scope, parameters(i), parameters(j));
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
                amb.unproven = kept_wildcard;
                return amb;
            }
            winner = i;
        }
    }
    if (winner == SIZE_MAX) {
        SpecMatch amb;
        amb.ambiguous = true;
        amb.constraint_undecided = kept_undecided;
        amb.unproven = kept_wildcard;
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

bool specializations_name_enclosing(const Declaration& primary,
                                    SymbolTable& st) {
    if (!class_of_scope(primary.owning_scope)) return false;
    for (const Declaration* spec : st.specializations_of(&primary)) {
        if (spec && specialization_names_enclosing(primary, *spec)) return true;
    }
    return false;
}

namespace {

// `type` with the plain aliases it is named by read, one after another: a
// block-scope `using O = Out<T>;` keeps its `T`.
NodePtr peel_named_aliases(NodePtr type) {
    for (int hop = 0; hop < 16 && type; ++hop) {
        const Declaration* d = nullptr;
        if (type->kind == NodeKind::NameRef) {
            d = type->resolved_decl;
        } else if (type->kind == NodeKind::QualifiedName
                   && !type->children.empty() && type->children.back()
                   && type->children.back()->kind == NodeKind::NameRef) {
            d = type->resolved_decl ? type->resolved_decl
                                    : type->children.back()->resolved_decl;
        }
        const Node* target = d && d->kind == DeclKind::Type && d->ast_node
                && !d->template_decl_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target) break;
        type = deep_copy(*target);
    }
    // `O::In`, too.
    if (type && type->kind == NodeKind::QualifiedName && type->children.size() > 1 && type->children[0]
        && type->children[0]->kind == NodeKind::NameRef && type->children[0]->resolved_decl
        && type->children[0]->resolved_decl->kind == DeclKind::Type)
        type->children[0] = peel_named_aliases(std::move(type->children[0]));
    return type;
}

// `Out<T>` as the body of the class template `Out` means itself.
NodePtr own_class_type(const Declaration& cls, const Node& at) {
    const Declaration& named =
        cls.specialization_of ? *cls.specialization_of : cls;
    NodePtr type = node_at(NodeKind::NameRef, at);
    type->text = named.name;
    type->resolved_decl = const_cast<Declaration*>(&named);
    NodePtr args;
    if (cls.specialization_args) {
        args = deep_copy(*cls.specialization_args);
    } else if (const Node* td = cls.template_decl_node) {
        if (td->children.empty() || !td->children[0]) return nullptr;
        args = node_at(NodeKind::TemplateArgList, at);
        for (const auto& p : td->children[0]->children) {
            NodePtr arg = node_at(NodeKind::NameRef, at);
            arg->text = p ? ast_helpers::template_param_name(*p)
                          : std::string_view{};
            arg->is_dependent = true;
            if (arg->text.empty()) return nullptr;
            if (p->is_pack) {
                NodePtr pack = node_at(NodeKind::PackExpansion, at);
                pack->children.push_back(std::move(arg));
                arg = std::move(pack);
            }
            args->children.push_back(std::move(arg));
        }
    }
    if (args) {
        NodePtr id = node_at(NodeKind::TemplateId, at);
        id->children.push_back(std::move(type));
        id->children.push_back(std::move(args));
        type = std::move(id);
    }
    if (const Declaration* outer = class_of_scope(cls.owning_scope)) {
        NodePtr qualifier = own_class_type(*outer, at);
        if (!qualifier) return nullptr;
        type = path_to_member(std::move(qualifier), std::move(type), at);
    }
    return type;
}

// The class around `primary` that `type` is, or has as a base.
EnclosingInstance enclosing_instance_of_type(const Node& type,
                                             const Declaration& primary,
                                             SymbolTable& st, int depth) {
    EnclosingInstance out;
    if (depth > 8) return out;
    const InstanceRegistry* reg = st.instance_registry();
    const Declaration* cls = class_declaration_of_type(type, st, nullptr, reg);
    if (cls && !cls->is_template && !is_member_of_template(*cls)) {
        if (!enclosing_levels(primary, cls).empty()) {
            out.instance = cls;
            return out;
        }
        for (const Declaration* base : concrete_member_bases(cls, st, reg)) {
            if (base && !base->is_template
                && !enclosing_levels(primary, base).empty()) {
                out.instance = base;
                return out;
            }
        }
        for (const Node* base : base_types_of(*cls)) {
            out = enclosing_instance_of_type(*base, primary, st, depth + 1);
            if (out) return out;
        }
        return out;
    }
    NodePtr read = peel_named_aliases(deep_copy(type));
    if (read && !tree_has_dependent_name_ref(*read)) {
        read = read_aliases(*read, st);
    }
    if (!read) return out;
    if (!enclosing_levels(primary, *read).empty()) {
        out.dependent = tree_has_dependent_name_ref(*read);
        out.written = std::move(read);
        return out;
    }
    // A class template derived from it: the base for these arguments.
    std::vector<PathComponent> path;
    append_path_components(*read, path);
    if (path.empty() || !path.back().args || !path.back().pin) return out;
    const Declaration* of = path.back().pin->specialization_of
        ? path.back().pin->specialization_of : path.back().pin;
    if (of->kind != DeclKind::Type || !of->template_decl_node
        || class_of_scope(of->owning_scope)
        || !st.specializations_of(of).empty()) {
        return out;
    }
    if (NodePtr filled = fill_defaulted_args(*read, st.target_info())) {
        read = std::move(filled);
        path.clear();
        append_path_components(*read, path);
    }
    std::vector<const Node*> args;
    for (const auto& a : path.back().args->children) args.push_back(a.get());
    SubstitutionMap map;
    SubstitutionPackMap packs;
    if (!bind_class_parameters(*of, args, map, packs)) return out;
    for (const Node* base : base_types_of(*of)) {
        const SubstitutionResult sub =
            substitute(*base, map, packs, st.target_info());
        if (!sub.ok || !sub.tree) continue;
        out = enclosing_instance_of_type(*sub.tree, primary, st, depth + 1);
        if (out) return out;
    }
    return out;
}

}  // namespace

// Contract in specialize.h.
EnclosingInstance class_of_head(const Node& head, const Declaration& primary,
                                SymbolTable& st) {
    const Node* name = &head;
    if (name->kind == NodeKind::TemplateId && !name->children.empty()) {
        name = name->children[0].get();
    }
    if (!name || !class_of_scope(primary.owning_scope)) return {};
    if (name->kind == NodeKind::NameRef) {
        // Named inside the class template: the class for its own parameters.
        EnclosingInstance self;
        const Declaration* owner = class_of_scope(primary.owning_scope);
        for (const Declaration* c = owner; c;
             c = class_of_scope(c->owning_scope)) {
            if (is_one_specialization(*c)) return {};
        }
        self.written = own_class_type(*owner, *name);
        self.dependent = self.written != nullptr;
        return self;
    }
    if (name->kind != NodeKind::QualifiedName || name->children.size() < 2) {
        return {};
    }
    if (name->children.size() == 2) {
        return name->children[0]
            ? enclosing_instance_of_type(*name->children[0], primary, st, 0)
            : EnclosingInstance{};
    }
    NodePtr qualifier = node_at(NodeKind::QualifiedName, *name);
    for (std::size_t i = 0; i + 1 < name->children.size(); ++i) {
        if (!name->children[i]) return {};
        qualifier->children.push_back(deep_copy(*name->children[i]));
    }
    return enclosing_instance_of_type(*qualifier, primary, st, 0);
}

namespace {

// `template <> template <class U> struct O<int>::P<char>::M<U *> { … };` is in no list an instance of `M` is chosen from:
// only the member templates of one class, `O<int>::M<U *>`, are put into its instance (`splice_member_specialization`). The
// name of such a template is not completed: it would find the class of the template, silently.
bool has_unplaced_partial_specialization(const Declaration& member, const SymbolTable& st) {
    for (const Node* args : st.qualified_specializations_named(member.name)) {
        if (!args) return true;
        if (!any_dependent_node(*args)) continue;
        const Node* const head = st.qualified_specialization_head(args);
        const Node* const path = head && head->kind == NodeKind::TemplateId && !head->children.empty() ? head->children[0].get() : nullptr;
        if (!path || path->kind != NodeKind::QualifiedName || !path->children[0] || path->children[0]->kind != NodeKind::TemplateId
            || any_dependent_node(*path->children[0])
            || std::any_of(path->children.begin() + 1, path->children.end(),
                           [](const NodePtr& c) { return !c || c->kind != NodeKind::NameRef; })) return true;
    }
    return false;
}

}  // namespace

NodePtr tree_in_enclosing_class(const Node& tree, const Node& head,
                                const Declaration& member,
                                const Node& template_decl, SymbolTable& st) {
    if (!class_of_scope(member.owning_scope)
        || has_unplaced_partial_specialization(member, st)) return nullptr;
    std::unordered_set<std::string_view> own;
    if (!template_decl.children.empty() && template_decl.children[0]) {
        for (const auto& p : template_decl.children[0]->children) {
            if (p) own.insert(ast_helpers::template_param_name(*p));
        }
    }
    if (!pattern_names_enclosing(member, tree, own)) return nullptr;
    const EnclosingInstance enclosing = class_of_head(head, member, st);
    if (!enclosing) return nullptr;
    EnclosingPatternBinder binder(st, member, enclosing);
    return binder.applies() ? binder.bind(tree, own) : nullptr;
}

NodePtr head_with_class_defaults(const Node& head, const Declaration& member,
                                 const Node& template_decl, SymbolTable& st,
                                 bool any_default) {
    if (!class_of_scope(member.owning_scope)
        || head.kind != NodeKind::TemplateId || head.children.size() < 2
        || !head.children[0] || !head.children[1]
        || head.children[1]->kind != NodeKind::TemplateArgList
        || template_decl.children.empty() || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const auto& params = template_decl.children[0]->children;
    const auto& written = head.children[1]->children;
    const std::size_t complete = completable_param_count(params);
    if (complete == std::string::npos || written.size() >= complete) {
        return nullptr;
    }
    if (has_unplaced_partial_specialization(member, st)) return nullptr;
    SubstitutionMap bindings;
    std::vector<NodePtr> tail;
    bool names_class = any_default;
    for (std::size_t i = 0; i < complete; ++i) {
        const Node* arg = nullptr;
        if (i < written.size()) {
            arg = written[i].get();
            if (!arg || arg->kind == NodeKind::PackExpansion) return nullptr;
        } else {
            const Node* def = ast_helpers::template_param_default(*params[i]);
            if (!def) return nullptr;
            NodePtr in_class = tree_in_enclosing_class(
                *def, *head.children[0], member, template_decl, st);
            if (in_class) names_class = true;
            NodePtr filled = fill_default_arg(in_class ? *in_class : *def,
                                              bindings, nullptr, head,
                                              st.target_info());
            if (!filled) return nullptr;
            filled->is_default_filled_arg = true;
            arg = filled.get();
            tail.push_back(std::move(filled));
        }
        const Node* name = ast_helpers::template_param_name_node(*params[i]);
        if (name) bindings[name->text] = arg;
    }
    if (!names_class) return nullptr;
    NodePtr full = deep_copy(head);
    for (auto& t : tail) full->children[1]->children.push_back(std::move(t));
    return full;
}

bool names_member_of_parameter(const Node& head) {
    const Node* name = &head;
    if (name->kind == NodeKind::TemplateId && !name->children.empty()) {
        name = name->children[0].get();
    }
    if (!name || name->kind != NodeKind::QualifiedName
        || name->children.size() < 2) {
        return false;
    }
    const Node* first = name->children[0].get();
    if (first && first->kind == NodeKind::TemplateId
        && !first->children.empty()) {
        first = first->children[0].get();   // `template <class> class O`
    }
    return first && first->kind == NodeKind::NameRef && first->is_dependent;
}

EnclosingInstance enclosing_instance_of_head(const Node& head,
                                             const Declaration& primary,
                                             SymbolTable& st) {
    return specializations_name_enclosing(primary, st)
        ? class_of_head(head, primary, st) : EnclosingInstance{};
}

namespace {

class EnclosingAliasReader {
public:
    explicit EnclosingAliasReader(SymbolTable& st) : st_(st), scope_(&st.root()) {}

    void read(Node& n) {
        const Scope* outside = scope_;
        if (const Scope* own = st_.scope_for(&n)) {
            scope_ = own;
        } else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::Block
                   || n.kind == NodeKind::ClassDecl
                   || n.kind == NodeKind::TemplateDecl) {
            scope_ = nullptr;   // its names are declared nowhere
        }
        if (n.kind == NodeKind::ClassDecl && !n.children.empty()
            && n.children.back()
            && n.children.back()->kind == NodeKind::ClassBody && scope_) {
            for (auto& c : n.children.back()->children) {
                if (c) name_class_in_member(*c, *scope_);
            }
        }
        if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
            && n.children[0]
            && n.children[0]->kind == NodeKind::QualifiedName) {
            Node& path = *n.children[0];
            if (name_class(path, path.children.size() - 1)) {
                name_arguments(*n.children[1]);
            }
        } else if (n.kind == NodeKind::QualifiedName) {
            for (std::size_t i = 1; i < n.children.size(); ++i) {
                if (n.children[i]
                    && n.children[i]->kind == NodeKind::TemplateId) {
                    Node& id = *n.children[i];
                    if (name_class(n, i) && id.children.size() >= 2
                        && id.children[1]) {
                        name_arguments(*id.children[1]);
                    }
                    break;
                }
            }
        }
        for (auto& c : n.children) {
            if (c) read(*c);
        }
        scope_ = outside;
    }

private:
    // The initialiser of a data member and the target of an alias are read
    // where the member is named, outside the class: `M<U, V>` in them is
    // `Out<T>::template M<U, V>`.
    void name_class_in_member(Node& member, const Scope& body) {
        switch (member.kind) {
            case NodeKind::DeclModifierList:
            case NodeKind::TemplateDecl:
                if (!member.children.empty() && member.children.back()) {
                    name_class_in_member(*member.children.back(), body);
                }
                return;
            case NodeKind::VarDecl:
                for (std::size_t i = 2; i < member.children.size(); ++i) {
                    if (member.children[i]) {
                        name_own_class(*member.children[i], body);
                    }
                }
                return;
            case NodeKind::UsingAliasDecl:
                if (member.children.size() >= 2 && member.children[1]) {
                    name_own_class(*member.children[1], body);
                }
                return;
            case NodeKind::TypedefDecl:
                if (!member.children.empty() && member.children[0]) {
                    name_own_class(*member.children[0], body);
                }
                return;
            default:
                return;
        }
    }
    void name_own_class(Node& n, const Scope& body) {
        for (auto& c : n.children) {
            if (c) name_own_class(*c, body);
        }
        if (n.kind != NodeKind::TemplateId || n.children.size() < 2
            || !n.children[0] || n.children[0]->kind != NodeKind::NameRef) {
            return;
        }
        Node& name = *n.children[0];
        for (const Scope* s = &body; s; s = s->parent) {
            const auto* found = s->find_direct(name.text);
            if (!found || found->empty()) continue;
            const Declaration* member = found->front();
            const Declaration* owner = class_of_scope(member->owning_scope);
            if (s->kind != ScopeKind::Class || !owner || !member->is_template
                || (name.resolved_decl && name.resolved_decl != member)
                || !specializations_name_enclosing(*member, st_)) {
                return;
            }
            for (const Declaration* c = owner; c;
                 c = class_of_scope(c->owning_scope)) {
                if (is_one_specialization(*c)) return;
            }
            NodePtr type = own_class_type(*owner, name);
            if (!type) return;
            n.children[0] = path_to_member(std::move(type),
                                           std::move(n.children[0]), n);
            return;
        }
    }

    // The type alias the name `n` in `scope` is; null when it is another
    // thing, a template parameter or a variable of that name among them.
    const Declaration* alias_named(const Node& n, const Scope* scope) const {
        if (n.kind != NodeKind::NameRef) return nullptr;
        const Declaration* d = n.resolved_decl;
        if (!d && scope) {
            LookupRequest req;
            req.path.push_back(n.text);
            req.from_scope = const_cast<Scope*>(scope);
            req.definition_context = true;
            req.tu = n.tu_index;
            const LookupResult hit = lookup_visible_at(st_, req, n.tu_order);
            if (!hit.is_ambiguous && hit.candidates.size() == 1) {
                d = hit.candidates[0];
            }
        }
        return d && d->kind == DeclKind::Type && d->ast_node
                && !d->template_decl_node
                && ast_helpers::alias_target_of(*d->ast_node) ? d : nullptr;
    }
    // What the alias `n` of `scope` stands for; or null. `scope` becomes the
    // one that is written in.
    const Node* named_by(const Node* n, const Scope*& scope) const {
        const Node* target = nullptr;
        for (int hop = 0; hop < 16 && n; ++hop) {
            const Declaration* alias = alias_named(*n, scope);
            if (!alias) break;
            n = target = ast_helpers::alias_target_of(*alias->ast_node);
            scope = alias->owning_scope;
        }
        return target;
    }
    const Node* named_by(const Node* n) const {
        const Scope* scope = scope_;
        return named_by(n, scope);
    }
    // The components of `target` followed by those of `path` from the second.
    static void replace_first(Node& path, const Node& target) {
        NodePtr named = deep_copy(target);
        ChildList children;
        if (named->kind == NodeKind::QualifiedName) {
            for (auto& c : named->children) children.push_back(std::move(c));
        } else {
            children.push_back(std::move(named));
        }
        for (std::size_t i = 1; i < path.children.size(); ++i) {
            children.push_back(std::move(path.children[i]));
        }
        path.children = std::move(children);
    }

    // Is `path[at]` a member template whose pick reads the enclosing class?
    // Then the class is named where `path[0]` is an alias of it.
    bool name_class(Node& path, std::size_t at) {
        if (at == 0 || !path.children[0]) return false;
        const Node* target = named_by(path.children[0].get());
        std::vector<PathComponent> to;
        append_path_components(target ? *target : *path.children[0], to);
        if (to.empty() || !to.back().args || !to.back().pin) return false;
        const Declaration* cls = to.back().pin;
        if (cls->specialization_of) cls = cls->specialization_of;
        if (cls->kind != DeclKind::Type || !cls->ast_node
            || cls->ast_node->kind != NodeKind::ClassDecl) {
            return false;
        }
        for (std::size_t i = 1; cls && i <= at; ++i) {
            const Node* name = path.children[i].get();
            if (name && name->kind == NodeKind::TemplateId
                && !name->children.empty()) {
                name = name->children[0].get();
            }
            const Scope* body = name && name->kind == NodeKind::NameRef
                ? class_scope_of(*cls) : nullptr;
            const auto* found = body ? body->find_direct(name->text) : nullptr;
            cls = found && !found->empty() ? found->front() : nullptr;
        }
        if (!cls || !specializations_name_enclosing(*cls, st_)) return false;
        if (target) replace_first(path, *target);
        return true;
    }

    // The aliases in the arguments of such a member template: a pattern is
    // compared with the type, and a block-scope alias is read nowhere else.
    void name_arguments(Node& args) {
        for (std::size_t i = 0; i < args.children.size(); ++i) {
            if (!args.children[i]) continue;
            Node& a = *args.children[i];
            if (a.kind == NodeKind::QualifiedName && !a.children.empty()
                && a.children[0]) {
                if (const Node* target = named_by(a.children[0].get())) {
                    replace_first(a, *target);
                }
            } else if (a.kind == NodeKind::NameRef) {
                // A template before its arguments, a member after its class.
                if (args.kind == NodeKind::TemplateId
                    || args.kind == NodeKind::QualifiedName) {
                    continue;
                }
                const Scope* scope = scope_;
                if (const Node* target = named_by(&a, scope)) {
                    NodePtr named = deep_copy(*target);
                    // `using In = typename O::In;` over an alias `O`.
                    if (named->kind == NodeKind::QualifiedName
                        && !named->children.empty() && named->children[0]) {
                        if (const Node* cls =
                                named_by(named->children[0].get(), scope)) {
                            replace_first(*named, *cls);
                        }
                    }
                    named->start_loc = a.start_loc;
                    named->end_loc = a.end_loc;
                    // erase + insert: `ChildList` caches each child's kind.
                    auto at = args.children.erase(
                        args.children.begin() + static_cast<std::ptrdiff_t>(i));
                    args.children.insert(at, std::move(named));
                }
                continue;
            }
            name_arguments(a);
        }
    }

    SymbolTable& st_;
    const Scope* scope_;   // around the node being read
};

}  // namespace

void name_enclosing_classes(Node& root, SymbolTable& st) {
    EnclosingAliasReader(st).read(root);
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

bool is_constructor_specialization(const Node& template_decl) {
    const Node* w = template_decl.kind == NodeKind::TemplateDecl ? template_wrapped_decl(template_decl) : nullptr;
    return w && (w->kind == NodeKind::CtorDef || w->kind == NodeKind::CtorDecl) && !w->children.empty()
        && w->children[0] && w->children[0]->kind == NodeKind::TemplateId;
}

// See specialize.h.
SelectionCounts selection_counts() {
    return {g_member_alias_proofs_on, g_member_alias_proof_cuts, strict_wildcard_accept_count(), g_viability_limits};
}
void repeat_selection_counts(const SelectionCounts& before, const SelectionCounts& after) {
    g_member_alias_proof_cuts += after.proof_cuts - before.proof_cuts;
    add_strict_wildcard_accepts(after.wildcards - before.wildcards);
}
