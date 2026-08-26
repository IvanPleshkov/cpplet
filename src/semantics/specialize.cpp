#include "semantics/specialize.h"

#include <cstdio>
#include <cstdlib>

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/symbol_table.h"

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
bool binding_provably_lacks_member(const Node& bound, std::string_view member) {
    if (is_definitely_memberless(bound)) return true;
    if (bound.kind != NodeKind::NameRef || member.empty()) return false;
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
        const SubstitutionMap& mapping) {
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
            && binding_provably_lacks_member(*it->second, member)) {
            if (g_dbg_spec) {
                std::fprintf(stderr, "spec-match: impossible member ::%s on binding kind=%d\n",
                             std::string(member).c_str(), (int)it->second->kind);
            }
            return true;
        }
    }
    for (const auto& c : pattern.children) {
        if (c && pattern_needs_impossible_member(*c, spec_tp, mapping)) {
            return true;
        }
    }
    return false;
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
bool try_match_spec(const Declaration& spec,
                    const std::vector<const Node*>& requested_args,
                    SpecMatch& out) {
    if (!spec.specialization_args) return false;
    const Node& spec_args = *spec.specialization_args;
    if (spec_args.kind != NodeKind::TemplateArgList) return false;
    auto spec_tp = spec_type_params(spec);

    // Locate at most one PackExpansion in spec args.
    std::size_t pack_pos = SIZE_MAX;
    for (std::size_t i = 0; i < spec_args.children.size(); ++i) {
        if (spec_args.children[i]->kind == NodeKind::PackExpansion) {
            if (pack_pos != SIZE_MAX) return false;  // multiple packs
            pack_pos = i;
        }
    }

    if (pack_pos == SIZE_MAX) {
        // No pack in spec — arity must match exactly.
        if (spec_args.children.size() != requested_args.size()) return false;
    } else {
        // head + tail = spec_args.size() - 1; need at least that many.
        if (requested_args.size() < spec_args.children.size() - 1) {
            return false;
        }
    }

    const std::size_t head_count =
        (pack_pos == SIZE_MAX) ? spec_args.children.size() : pack_pos;
    const std::size_t tail_count =
        (pack_pos == SIZE_MAX) ? 0
                                : (spec_args.children.size() - pack_pos - 1);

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
        if (!match_at(*spec_args.children[i], *requested_args[i])) return false;
    }
    // Tail positions.
    if (tail_count > 0) {
        const std::size_t tail_base = requested_args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            if (!match_at(*spec_args.children[pack_pos + 1 + k],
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
        const Node& pack_pattern_holder = *spec_args.children[pack_pos];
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
    for (const auto& sa : spec_args.children) {
        if (sa && pattern_needs_impossible_member(*sa, spec_tp,
                                                   out.spec_mapping)) {
            return false;
        }
    }
    return true;
}

}  // namespace

SpecMatch select_specialization(const SymbolTable& st,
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
        if (try_match_spec(*spec, requested_args, cand.match)) {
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
    std::vector<std::vector<const Node*>> spec_args_cache(matches.size());
    std::vector<std::unordered_set<std::string_view>> spec_tp_cache(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const Node& sa = *matches[i].spec->specialization_args;
        for (const auto& c : sa.children) {
            spec_args_cache[i].push_back(c.get());
        }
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
