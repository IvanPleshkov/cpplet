#include "semantics/lookup.h"

#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <utility>

#include "parser/ast.h"
#include "semantics/canonical_name.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/constraint.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

namespace {

bool is_type_decl(const Declaration& d) {
    return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias;
}

// A template parameter is filed under one DeclKind (`TemplateParam`)
// whatever it names — a type, a value, or a template. The
// Ambiguous-resolver's type-vs-value question still has a definite
// answer for it, spelled by the parameter's AST node kind: inside
// `template<typename U> U conv(int t) { return (U)t; }` the
// parenthesised `U` is a TYPE, so the cast reading wins even though
// the name is dependent. Without this the lookup came back neither
// type-only nor value-only, the Ambiguous survived substitution (by
// then its cast alternative holds a `BuiltinType`, a shape the
// name-based matcher can't key on either) and reached the lowerer as
// a Placeholder (#669).
bool is_type_param_decl(const Declaration& d) {
    return d.kind == DeclKind::TemplateParam
        && d.ast_node
        && d.ast_node->kind == NodeKind::TemplateTypeParam;
}

bool is_value_param_decl(const Declaration& d) {
    return d.kind == DeclKind::TemplateParam
        && d.ast_node
        && d.ast_node->kind == NodeKind::TemplateNonTypeParam;
}

// Thin wrapper over the shared `canonical::spell` helper (see
// `semantics/canonical_name.h`) so the alias-target lookup uses the
// SAME canonical-name function the instantiator's registration
// path uses. Pre-extraction this was a 90-line duplicate of the
// instantiator's `spell`; keeping them in sync by hand drifted
// (BuiltinType modifier ordering, NameRef alias peeling).
bool spell_type_canonical(const Node& n, std::string& out,
                          const target::TargetInfo& ti) {
    return canonical::spell(n, out, ti);
}

// Scratch storage for one `walk_chain` call. The union/dtor-filtered
// candidate lists cannot be shared between nested walks: `walk_chain`
// hands back a pointer INTO this storage and its caller iterates that
// pointer while calling `alias_target_scope` per candidate, which
// reenters `walk_chain` (#387). With one shared buffer the nested walk
// clear()ed the vector the outer loop was mid-iteration over —
// reallocating it is a use-after-free, and refilling it silently swaps
// the remaining candidates for the nested walk's. Owning the storage in
// the caller's frame makes nesting safe by construction; the lifetime
// rule is then just "the buffer outlives the loop", which the type
// enforces.
// A nested-name-specifier ignores values/functions before deciding which
// scope declares its name ([basic.lookup.qual]/1). An alias remains a hit
// even when its target cannot introduce a scope.
bool qualifier_declaration(const Declaration* d) {
    if (!d) return false;
    if (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias
        || d->kind == DeclKind::Namespace) return true;
    return d->kind == DeclKind::TemplateParam && d->ast_node
        && (d->ast_node->kind == NodeKind::TemplateTypeParam
            || d->ast_node->kind == NodeKind::TemplateTemplateParam);
}

struct WalkScratch {
    const SymbolTable* definition_st = nullptr;
    bool excluded_dependent_base = false;
    // Diagnostic-only replay; never contributes lookup candidates.
    bool inspect_primary_members = false;
    bool qualifiers_only = false;
    std::vector<Declaration*> qualifiers;
    std::vector<Declaration*> using_members;
    std::vector<Declaration*> inline_members;   // own bucket plus the inline children's
    std::vector<Declaration*> uni;      // the unioned candidate set
    std::vector<Declaration*> nodtor;   // direct hit minus dtor entries
    // #1397 — direct hit minus the names a lambda would have to
    // CAPTURE, used only past a `Scope::lambda_enclosing` edge. Its own
    // buffer because the dtor/TU strip above may already own `nodtor`
    // for the same bucket, and refilling a vector from itself empties it.
    std::vector<Declaration*> nocap;
    // #1716 — the using-directive nominations the walk has collected
    // from the scopes it already passed (transitively, [namespace.udir]/4)
    // and not yet attached to a namespace scope (`ud_pending`), every
    // namespace ever nominated in this walk (`ud_seen`), and the ones
    // attached at the current scope (`ud_here`). See `walk_chain`.
    std::vector<const Scope*> ud_pending;
    std::vector<const Scope*> ud_seen;
    std::vector<const Scope*> ud_here;
    // time4 — `collect_using_nominees`'s DFS stack, reused so a lookup
    // that passes a directive-holding scope (under `--program`, EVERY
    // lookup that reaches the merged global scope) allocates nothing.
    std::vector<const Scope*> ud_work;
    // #1759 — the asking TU, for the per-directive TU stamp
    // (`Scope::using_directive_tus`); 0 = no TU context, no filter.
    std::uint32_t tu = 0;
    std::uint32_t declared_before_order = 0;
    // #1708 — `LookupRequest::lambda_template_stop`.
    bool lambda_template_stop = true;
    // #3073 — `LookupRequest::unevaluated_operand`.
    bool unevaluated_operand = false;
    bool global_qualified = false;   // `LookupRequest::global_qualified`
};

// #798 — TU-local visibility (`decl_visible_in_tu`, declaration.h, holds
// the contract): `--program` merges every TU's declarations into ONE
// scope tree, so TU 3's unnamed-namespace `helper` shares a bucket with
// TU 5's. Each is visible only to the TU that wrote it.
//
// #1779 / #1759 — and the same merge puts every TU's NAMESPACE-scope
// names in one bucket: TU 3's `int k()` sat next to nothing of TU 2's
// and answered TU 2's `k()` over TU 2's own unnamed-namespace `k`; TU 2's
// `::g` beat TU 1's using-directive nominee `a::g` in TU 1, which never
// declares `::g`. A declaration whose name the asking TU does not
// declare in that scope (`Declaration::ns_name_tus`) is another TU's
// entity: it reaches the asker at link time, through a declaration the
// asker writes itself, never by name. Same one-sided stand-downs.
}  // namespace
bool visible_in_tu(const Declaration* d, std::uint32_t tu) {
    if (!decl_visible_in_tu(d, tu)) return false;
    // A declaration WRITTEN in the asking TU is its own, whatever the
    // set says (a TU-local `static` of the same name took its TU out).
    return !d || tu == 0 || !d->ns_name_tus || d->ns_name_tus->has(tu)
           || (d->ast_node && d->ast_node->tu_index == tu);
}
namespace {

// True when `bucket` holds at least one declaration `tu` may not see.
bool has_foreign_tu_local(const std::vector<Declaration*>& bucket,
                          std::uint32_t tu) {
    if (tu == 0) return false;
    // Every namespace-scope Declaration of one (scope, name) shares ONE
    // TuSet (a header function redeclared by N TUs is a bucket of N), so
    // the set is tested once per distinct set, not once per Declaration.
    const TuSet* passed = nullptr;
    for (const Declaration* d : bucket) {
        if (!decl_visible_in_tu(d, tu)) return true;
        if (!d || !d->ns_name_tus || d->ns_name_tus == passed) continue;
        if (d->ns_name_tus->has(tu)) {
            passed = d->ns_name_tus;
            continue;
        }
        if (!(d->ast_node && d->ast_node->tu_index == tu)) return true;
    }
    return false;
}

// Forward decl — `alias_target_scope` falls back to walk_chain when
// the resolver didn't pin the alias body's class-template head.
const std::vector<Declaration*>* walk_chain(const Scope* from,
                                             std::string_view name,
                                             bool& ambiguous_out,
                                             WalkScratch& scratch,
                                             std::uint32_t tu);

// Like `spell_type_canonical` but additionally fills defaults for
// nested TemplateId args, so the registered instance name (which
// always uses the fully default-expanded shape — `duration<int64_t,
// ratio<1, 1>>` not `duration<int64_t, ratio<1>>`) lines up. Used
// by the alias-target lookup path for `using A = Cls<Inner<x>>;`
// shapes where the inner template carries its own default args.
// CB-T4.5 (chrono::seconds).
//
// #1049 A4 — this IS the shared engine, run under
// `canonical::lookup_fill()`. The 68-line recursion that lived here is
// gone; its three deviations from the registry key are `Contract`
// data: `Defaults::Fill` with `FillGap::Exact` (walk the PRIMARY's
// parameter list and take the arg or its default at EVERY position; an
// arg list longer than the parameter list fails), `head_verbatim` +
// `Path::LeafHeads` (every TemplateId head is the leaf's raw text —
// no alias peel and no #657 prefix, unlike the engine's own head; the
// registry buckets instances under that bare leaf). This copy's
// fallback (a head with no resolved primary spells plainly — we
// cannot tell what to fill) and its primary lookup (a QualifiedName's
// OWN `resolved_decl` wins over its leaf's) are no longer data:
// A9e retired `Fallback` and `FillHead`, and the engine now gives
// EVERY preset this copy's two answers.
bool spell_type_canonical_with_defaults(const Node& n, std::string& out,
                                        const target::TargetInfo& ti) {
    // ENTRY `Pos::Arg`: the copy's non-TemplateId leg was
    // `spell_type_canonical(n, out)` = `canonical::spell(n, out)`,
    // whose position is `Pos::Arg` (A4 round 2 entry-position audit).
    return canonical::spell(n, canonical::lookup_fill(ti), out,
                            canonical::Pos::Arg);
}

// The type `n` with the aliases and the alias templates in it replaced by what they name, `Base*` with
// `using Base = conditional_t<C, const V, V>;`. False: there are none.
static bool reduce_aliases_in(NodePtr& n, int depth = 0) {
    if (!n || depth > 16) return false;
    if (NodePtr named = canonical::reduce_arg_in_environment(*n)) {
        n = std::move(named);
        reduce_aliases_in(n, depth + 1);
        return true;
    }
    const Declaration* const d = n->kind == NodeKind::NameRef ? n->resolved_decl : nullptr;
    const Node* const target = d && !d->is_template && !d->is_dependent && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
    if (target && !tree_has_dependent_name_ref(*target)) {
        n = deep_copy(*target);
        reduce_aliases_in(n, depth + 1);
        return true;
    }
    if (n->kind != NodeKind::PointerType && n->kind != NodeKind::ReferenceType && n->kind != NodeKind::QualifiedType) return false;
    return !n->children.empty() && reduce_aliases_in(n->children[0], depth + 1);
}

// The arguments of the template-id `id` that an alias writes, as the types they name:
// an instance is filed under those.
bool reduce_alias_arguments(Node& id) {
    bool any = false;
    if (id.children.size() >= 2 && id.children[1])
        for (NodePtr& arg : id.children[1]->children) any = reduce_aliases_in(arg) || any;
    return any;
}

// Chase a Declaration that names a type-alias (`using T = …;` or
// `typedef … T;`) to the underlying class Declaration's
// `introduced_scope`. Aliases have `introduced_scope == nullptr`
// (no new lexical scope). The target's `resolved_decl` lands on
// the primary template Declaration; if the target is a TemplateId
// we re-look-up the canonical instance name in the primary's
// owning namespace to land on the materialised instance.
//
// Without this chase, qualified-name lookups like `T::allocate`
// (where `using T = std::allocator_traits<std::allocator<int>>;`)
// terminate after resolving `T` because the alias has no child
// scope to step into.
Scope* alias_target_scope_hop(SymbolTable& st, const Declaration* d, int hops);
Scope* specialization_scope(SymbolTable& st, const Node& id, const Declaration& of, const Scope& at);

Scope* alias_target_scope(SymbolTable& st, const Declaration* d) {
    return alias_target_scope_hop(st, d, 0);
}

Scope* alias_target_scope_hop(SymbolTable& st, const Declaration* d, int hops) {
    if (!d || !d->ast_node || !d->owning_scope) return nullptr;
    // The alias's own table names the target its key is spelled for.
    const ::target::TargetInfo& ti = target_of(*d->owning_scope);
    const Node& a = *d->ast_node;
    const Node* target = nullptr;
    if (a.kind == NodeKind::UsingAliasDecl && a.children.size() >= 2) {
        target = a.children[1].get();
    } else if (a.kind == NodeKind::TypedefDecl && a.children.size() >= 2) {
        target = a.children[0].get();
    } else {
        return nullptr;
    }
    if (!target) return nullptr;
    // `using true_type = bool_constant<true>;` names an `integral_constant<bool, true>`.
    NodePtr expanded;
    if (target->kind == NodeKind::TemplateId)
        if (const Node* named = written_class(*target, expanded)) target = named;
    // Step 1 — pin the primary class / type Declaration the target
    // names. Resolver-pinned hits sit on the leaf NameRef of a
    // chained QualifiedName or on the TemplateId head's NameRef
    // (which may itself wrap a QualifiedName like `std::Cls`).
    auto pinned = [](const Node& n) -> const Declaration* {
        return n.resolved_decl;
    };
    const Declaration* tgt_decl = pinned(*target);
    if (!tgt_decl && target->kind == NodeKind::QualifiedName
        && !target->children.empty()
        && target->children.back()) {
        const Node& leaf = *target->children.back();
        tgt_decl = pinned(leaf);
        if (!tgt_decl && leaf.kind == NodeKind::TemplateId
            && !leaf.children.empty() && leaf.children[0]) {
            tgt_decl = pinned(*leaf.children[0]);
        }
    }
    if (!tgt_decl && target->kind == NodeKind::TemplateId
        && !target->children.empty() && target->children[0]) {
        const Node& head = *target->children[0];
        tgt_decl = pinned(head);
        if (!tgt_decl && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            tgt_decl = pinned(*head.children.back());
        }
        // Fallback: when the resolver didn't pin the head (multi-
        // candidate primary-plus-specs in std headers leave the
        // QualifiedName head's leaf NameRef unbound), walk the
        // alias's own owning_scope chain to find the template.
        // Required so `using T = std::char_traits<char>;
        // T::length(...)` can find the `char_traits` template
        // through `std::` without a pre-pinned hit on the alias
        // body.
        if (!tgt_decl && d->owning_scope) {
            // Build the head's path. QualifiedName carries the full
            // chain (`std`, `char_traits`); NameRef gives the bare
            // leaf.
            std::vector<std::string_view> path;
            if (head.kind == NodeKind::QualifiedName) {
                for (const auto& c : head.children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        path.clear();
                        break;
                    }
                    path.push_back(c->text);
                }
            } else if (head.kind == NodeKind::NameRef) {
                path.push_back(head.text);
            }
            // Multi-component lookup: walk_chain to find the first
            // component (typically a namespace), then step into each
            // subsequent scope via `find_direct`.
            if (!path.empty()) {
                bool ambiguous_dummy = false;
                const Scope* cur_scope = nullptr;
                WalkScratch scratch;
                const auto* first = walk_chain(
                    d->owning_scope, path[0], ambiguous_dummy, scratch,
                    // #798: the alias body is spelled in the TU that
                    // wrote the alias — that TU is the asking side.
                    d->ast_node ? d->ast_node->tu_index : 0);
                if (first) {
                    for (const Declaration* cand : *first) {
                        if (!cand) continue;
                        Scope* cs = cand->introduced_scope;
                        if (!cs && (cand->kind == DeclKind::Type
                                     || cand->kind == DeclKind::TypeAlias)) {
                            // Skip non-scope-bearing first matches —
                            // they can't continue the chain.
                            continue;
                        }
                        if (path.size() == 1) {
                            if (cand->kind == DeclKind::Type
                                && cand->is_template) {
                                tgt_decl = cand;
                                break;
                            }
                            continue;
                        }
                        cur_scope = cs;
                        if (cur_scope) break;
                    }
                }
                for (std::size_t i = 1;
                     i < path.size() && cur_scope && !tgt_decl; ++i) {
                    const auto* hit = cur_scope->find_direct(path[i]);
                    if (!hit) break;
                    const Scope* next = nullptr;
                    for (const Declaration* cand : *hit) {
                        if (!cand) continue;
                        if (i + 1 == path.size()) {
                            if (cand->kind == DeclKind::Type
                                && cand->is_template) {
                                tgt_decl = cand;
                                break;
                            }
                            continue;
                        }
                        if (cand->introduced_scope) {
                            next = cand->introduced_scope;
                            break;
                        }
                    }
                    cur_scope = next;
                }
            }
        }
    }
    if (!tgt_decl) return nullptr;

    // Step 2 — when the target was a TemplateId, the pinned decl is
    // typically the primary template (`introduced_scope` is the
    // TemplateParams wrapper, not the class body). Spell the
    // TemplateId canonically and re-look-up the instance under
    // the primary's owning namespace.
    const auto instance_scope = [&](const Node& id) -> Scope* {
        // #1049 A5 — the shared `bare head + '<' + args + '>'` frame.
        // Both legs are on the REGISTRY-KEY contract here:
        // `spell_type_canonical` is the thin `canonical::spell`
        // wrapper at the top of this file, on the head leaf and on
        // every arg alike.
        NodePtr bound_leaf = deep_copy(
            canonical::template_id_head_leaf(*id.children[0]));
        // Step 1 may have resolved an unpinned qualified head. Give
        // the shared speller that declaration too, so the instance key
        // retains its namespace even when reached through an alias.
        bound_leaf->resolved_decl = tgt_decl;
        const Node& leaf = *bound_leaf;
        auto spell_one = [](const Node& n, std::string& o,
                            const ::target::TargetInfo& ti) {
            return spell_type_canonical(n, o, ti);
        };
        std::string canon;
        {
            const bool ok = canonical::spell_template_id(
                leaf,
                id.children.size() >= 2 ? id.children[1].get() : nullptr,
                spell_one, spell_one, canon, ti);
            if (ok) {
                auto enter_instance = [](Scope* s) -> Scope* {
                    Scope* body =
                        scope_pred::class_body_of_template_params(s);
                    return body ? body : s;
                };
                if (const auto* bucket =
                        tgt_decl->owning_scope->find_direct(canon)) {
                    for (Declaration* inst : *bucket) {
                        if (inst && inst->introduced_scope) {
                            return enter_instance(inst->introduced_scope);
                        }
                    }
                }
                // CB-48 follow-on — the alias spells the short form
                // (`duration<int64_t>`) but the registry holds the
                // default-expanded canonical (`duration<int64_t,
                // ratio<1, 1>>`). Walk the primary template's
                // parameter list, fill defaults for any positions the
                // alias's TemplateArgList didn't cover, and re-search
                // the bucket. The defaults already lived on the
                // primary's TemplateDecl — the same source
                // `canonicalize_template_id_with_defaults` in lower.cpp
                // consults at IR time.
                if (tgt_decl->is_template
                    && tgt_decl->template_decl_node
                    && tgt_decl->template_decl_node->kind
                            == NodeKind::TemplateDecl
                    && !tgt_decl->template_decl_node->children.empty()) {
                    const Node& tparams =
                        *tgt_decl->template_decl_node->children[0];
                    if (tparams.kind == NodeKind::TemplateParamList) {
                        // #1049 A5 — the SAME frame, over a
                        // defaults-completed arg list. Registry-key
                        // contract on the head; the arg speller is
                        // lookup's default-filling wrapper. Only the
                        // arg LIST is built here — the fill policy
                        // itself becomes `Defaults::Fill` in A4.
                        const std::size_t n_params =
                            tparams.children.size();
                        const std::size_t n_args =
                            id.children.size() >= 2
                            && id.children[1]
                            ? id.children[1]->children.size()
                            : 0;
                        bool ok2 = n_args <= n_params;
                        std::vector<const Node*> filled;
                        filled.reserve(n_params);
                        for (std::size_t i = 0; ok2 && i < n_params; ++i) {
                            const Node* arg_n = nullptr;
                            if (i < n_args
                                && id.children[1]
                                && id.children[1]->children[i]) {
                                arg_n = id.children[1]->children[i].get();
                            } else if (const Node* p =
                                           tparams.children[i].get()) {
                                arg_n = ast_helpers::template_param_default(*p);
                            }
                            if (!arg_n) { ok2 = false; break; }
                            filled.push_back(arg_n);
                        }
                        std::string with_defaults;
                        if (ok2) {
                            auto spell_filled =
                                [](const Node& n, std::string& o,
                                   const ::target::TargetInfo& ti) {
                                    return
                                        spell_type_canonical_with_defaults(
                                            n, o, ti);
                                };
                            ok2 = canonical::spell_template_id(
                                leaf, filled, spell_one, spell_filled,
                                with_defaults, ti);
                            if (ok2) {
                                if (with_defaults != canon) {
                                    if (const auto* bucket =
                                            tgt_decl->owning_scope
                                                ->find_direct(
                                                    with_defaults)) {
                                        for (Declaration* inst : *bucket) {
                                            if (inst
                                                && inst->introduced_scope) {
                                                return enter_instance(
                                                    inst->introduced_scope);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return nullptr;
    };
    if (target->kind == NodeKind::TemplateId && tgt_decl->owning_scope) {
        if (Scope* s = instance_scope(*target)) return s;
        // An argument may be written with an alias template of a class,
        // `using NA = typename Tr<A>::template rebind<T*>; using Ts = Tr<NA>;`:
        // the instance is filed under the type that it names.
        NodePtr reduced = deep_copy(*target);
        if (reduce_alias_arguments(*reduced))
            if (Scope* s = instance_scope(*reduced)) return s;
    }
    // An alias OF AN ALIAS (`using A = ns::SC; using B = A; B::now()`,
    // [dcl.typedef]/2: `B` names the same type `A` does): the pinned
    // target is itself an alias Declaration with no scope of its own, so
    // chase it the same way. A cyclic chain is ill-formed; the bound
    // only keeps a malformed tree from recursing forever.
    if (!tgt_decl->introduced_scope && !tgt_decl->is_dependent
        && tgt_decl != d && hops < 16) {
        return alias_target_scope_hop(st, tgt_decl, hops + 1);
    }
    // A chased hop answers only with the class the chain DENOTES. The
    // one-hop fallback above hands back a class TEMPLATE's own scope
    // when the specialization's instance is not found (an unspellable
    // or not-yet-filed key, `R<g(P1::num, P2::num), 3>` reached through
    // an instance's member alias) — the pattern's members, not the
    // specialization's. At the first hop that is the pre-existing
    // answer the callers are built around; one alias further it would
    // replace their own (correct) resolution of the chain, so refuse.
    if (hops > 0 && tgt_decl->is_template) return nullptr;
    // The members of a specialization are its own: `using L = numeric_limits<int>;
    // int a[L::digits];`.
    const Node* id = target;
    if (id->kind == NodeKind::QualifiedName) id = id->children.back().get();
    if (id && id->kind == NodeKind::TemplateId && tgt_decl->has_specialization)
        return specialization_scope(st, *id, *tgt_decl, *d->owning_scope);
    return tgt_decl->introduced_scope;
}

// The scope of the class template or of its specialization that `id`, written in `at`,
// chooses; null where that is not known yet.
Scope* specialization_scope(SymbolTable& st, const Node& id, const Declaration& of, const Scope& at) {
    for (const Scope* s = &at; s; s = s->parent)
        if (s->kind == ScopeKind::TemplateParams && !s->by_name.empty()) return nullptr;
    // The choice may look up a name behind the same alias.
    static std::vector<const Node*> asked;
    if (std::find(asked.begin(), asked.end(), &id) != asked.end()) return nullptr;
    asked.push_back(&id);
    const SpecMatch pick = select_specialization_for_template_id(st, of, id);
    asked.pop_back();
    if (pick.undecided || pick.ambiguous || pick.constraint_undecided) return nullptr;
    return (pick.spec ? pick.spec : &of)->introduced_scope;
}

bool is_value_decl(const Declaration& d) {
    return d.kind == DeclKind::Variable
        || d.kind == DeclKind::Function
        || d.kind == DeclKind::Enumerator;
}

// #1283 gap 4i — a base-specifier may WRITE a type alias
// (`using BaseD = Base<double>; struct V : BaseD`, and the `typedef`
// / alias-of-alias / namespace-qualified / class-scope spellings of
// the same). The alias name is where the base's template ARGUMENTS
// survive on this shape, so `instantiated_base_scope` below — which
// re-spells the base from the BaseSpec node — saw a NameRef instead of
// a TemplateId, declined, and the caller fell back to the PRIMARY's
// scope, whose members are still spelled in the primary's own
// parameters: `auto& a = v.at(1)` on `Base<double>::at` came back
// `U&`, stayed undeduced and lowered to the half-typed `(Reference ?)`
// this issue is about.
//
// Follow the alias to what it NAMES, through the pin the resolver put
// on the written name (`resolved_decl` → the alias declaration → its
// target TYPE NODE), never by re-looking the name up: the target is
// spelled in the alias's own scope and a re-lookup from here would
// resolve it somewhere else (#1417). An alias TEMPLATE is left alone —
// binding its own parameters to the arguments written here needs the
// substitution engine, which this layer has no access to.
const Node* peel_base_spec_alias(const Node& written) {
    const Node* n = &written;
    for (int hop = 0; n && hop < 4; ++hop) {
        if (n->kind == NodeKind::QualifiedType && !n->children.empty()) {
            n = n->children[0].get();
            continue;
        }
        // A TemplateId here is either a real class template (done) or
        // an alias template (out of scope, see above) — either way the
        // walk stops.
        if (n->kind != NodeKind::NameRef
            && n->kind != NodeKind::QualifiedName) {
            break;
        }
        const Declaration* d = n->resolved_decl;
        if (!d && n->kind == NodeKind::QualifiedName
            && !n->children.empty() && n->children.back()) {
            d = n->children.back()->resolved_decl;
        }
        // A class Declaration has a scope of its own; only an alias
        // (no scope, an alias ast_node) is followed.
        if (!d || d->introduced_scope || !d->ast_node) break;
        const Node& ad = *d->ast_node;
        const Node* tgt = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
            tgt = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl && !ad.children.empty()) {
            tgt = ad.children[0].get();
        }
        if (!tgt || tgt == n) break;
        n = tgt;
    }
    return n;
}

// #2127 — the filed INSTANCE a class-template-id names as WRITTEN in
// a declaration of a derived class: a BaseSpec's type (already peeled
// of a #1283 gap 4i alias by the caller) or a using-declaration's
// nested-name-specifier (`using B<long>::operator+=;`). `primary` is
// the class template the id must name; its instances are registered
// under their canonical spelling in the primary's owning scope. Null
// when `written` is not a template-id of `primary`, or before the
// instance is filed. ONE speller for both sites: a BaseSpec and a
// using-declaration naming the same base must land on the same class.
static Scope* written_template_id_instance_scope(const Node& written,
                                                 const Declaration* primary) {
    if (!primary || !primary->owning_scope) return nullptr;
    if (written.kind != NodeKind::TemplateId
        || written.children.empty() || !written.children[0]) {
        return nullptr;
    }
    // The TemplateId head is a bare NameRef (`TB<int>`) or a
    // QualifiedName (`ns::TB<int>`). Its leaf must designate this
    // primary; the registry frame below restores namespace/owner identity.
    const Node& head = *written.children[0];
    std::string_view leaf;
    if (head.kind == NodeKind::NameRef) {
        leaf = head.text;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()
               && head.children.back()->kind == NodeKind::NameRef) {
        leaf = head.children.back()->text;
    }
    if (leaf.empty() || leaf != primary->name) return nullptr;
    // No instance has an argument that depends on a parameter.
    if (!primary->owning_scope->instantiated.count(leaf) || tree_has_dependent_name_ref(written)) return nullptr;
    // Instance buckets use registry identity, including the enclosing
    // class of a member template. A leaf scope-walk spelling loses it.
    NodePtr owned = deep_copy(written);
    owned->children[0]->resolved_decl = primary;
    const auto& ti = target_of(*primary->owning_scope);
    if (NodePtr completed = complete_defaulted_template_args(*owned, ti)) {
        owned = std::move(completed);
    }
    auto spell_head = [](const Node& n, std::string& out,
                         const target::TargetInfo&) -> bool {
        canonical::spell_head_ns_prefix(n, out);
        out.append(n.text.data(), n.text.size());
        return !n.text.empty();
    };
    NodePtr head_leaf = deep_copy(canonical::template_id_head_leaf(*owned->children[0]));
    head_leaf->resolved_decl = primary;
    const auto filed = [&]() -> decltype(primary->owning_scope->find_direct(leaf)) {
        std::string spelled;
        canonical::spell_member_template_owner_prefix(primary, nullptr, spelled);
        const std::size_t owner_prefix_size = spelled.size();
        if (!canonical::spell_template_id(*head_leaf,
                owned->children.size() > 1 ? owned->children[1].get() : nullptr,
                spell_head, spell_type_canonical, spelled, ti)) return nullptr;
        const auto* bucket = primary->owning_scope->find_direct(spelled);
        // A nested instance is registered under its local template-id in the
        // already selected owner scope; the registry key also includes that
        // owner's specialization. Keep the owner fixed while reading its bucket.
        if (!bucket && owner_prefix_size && scope_pred::is_class(primary->owning_scope))
            bucket = primary->owning_scope->find_direct(
                std::string_view(spelled).substr(owner_prefix_size));
        return bucket;
    };
    const auto* bucket = filed();
    if (!bucket && reduce_alias_arguments(*owned)) bucket = filed();

    if (!bucket) return nullptr;
    for (Declaration* inst : *bucket) {
        if (!inst || inst->kind != DeclKind::Type) continue;
        Scope* s = inst->introduced_scope;
        if (scope_pred::is_class(s)) return s;
    }
    return nullptr;
}

// Every BaseSpec of `derived`'s ClassDecl, in declaration order. The
// callers' lists are short and built per base lookup, so they stay on
// the stack.
static void base_specs_of(const Declaration* derived,
                          SmallVec<const Node*, 4>& out) {
    if (!derived || !derived->ast_node
        || derived->ast_node->kind != NodeKind::ClassDecl) {
        return;
    }
    for (const auto& c : derived->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            out.push_back(c.get());
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& bs : c->children) {
                if (bs && bs->kind == NodeKind::BaseSpec) {
                    out.push_back(bs.get());
                }
            }
        }
    }
}

// The class a template-id of a base names does not change once it is made, and every lookup in a derived class asks
// for it. By the serial of the BaseSpec, or of the template-id in it that the instantiator made a class for.
static std::unordered_map<std::uint64_t, std::pair<const Declaration*, Scope*>>& classes_of_bases() {
    static std::unordered_map<std::uint64_t, std::pair<const Declaration*, Scope*>> made;
    return made;
}

// The instance one BaseSpec names when it names one of `base`.
static Scope* base_spec_instance_scope(const Node& bs,
                                       const Declaration* base) {
    if (bs.children.empty() || !bs.children[0]) return nullptr;
    auto& made = classes_of_bases();
    if (const auto it = made.find(bs.serial); it != made.end() && it->second.first == base) return it->second.second;
    // #1283 gap 4i — the base may be written through an alias.
    NodePtr expanded;
    const Node* peeled = written_class(*bs.children[0], expanded);
    Scope* const s = written_template_id_instance_scope(peeled ? *peeled : *bs.children[0], base);
    if (s) {
        made[bs.serial] = {base, s};
        return s;
    }
    // Its arguments can need an evaluation that no spelling does: `F<Rest, std::conditional<has<H>(), A, B>::type>`.
    const Node& named = bs.children[0]->kind == NodeKind::QualifiedName && !bs.children[0]->children.empty()
                            && bs.children[0]->children.back() ? *bs.children[0]->children.back() : *bs.children[0];
    const auto it = made.find(named.serial);
    return it != made.end() && it->second.first == base ? it->second.second : nullptr;
}

// Resolve a class-TEMPLATE base to the scope of its INSTANTIATED
// class. `struct DT : TB<int>` records the PRIMARY template's
// Declaration in `derived->bases` (scope_builder's CB-211 base
// lambda), whose `introduced_scope` is the TemplateParams wrapper —
// the members one level down are the UNSUBSTITUTED ones. What the
// program actually inherits lives in the registered instance
// `TB<int>`: instantiate_materialize.cpp registers it as a Declaration under its
// canonical name in the primary's owning scope, with a proper Class
// scope holding the substituted members.
//
// Re-spell that canonical name from the derived class's own
// BaseSpec (the only place the base's template arguments survive)
// and look the instance up, exactly the way `alias_target_scope`
// lands on an instance for `using A = Cls<int>;` (#572).
//
// Returns null before the instance exists (a lookup during an early
// resolve round, or a dependent base inside a template body) — the
// caller then falls back to the primary's scope. It answers with the
// FIRST BaseSpec naming `base`: with `D : TB<char>, TB<long>` that is
// a base-order guess (#2127) — `class_template_base_instance_scopes`
// hands back every instance for a caller that must not guess.
Scope* instantiated_base_scope(const Declaration* derived,
                               const Declaration* base) {
    if (!derived || !base || !base->owning_scope) return nullptr;
    SmallVec<const Node*, 4> specs;
    base_specs_of(derived, specs);
    for (const Node* bs : specs) {
        if (Scope* s = base_spec_instance_scope(*bs, base)) return s;
    }
    return nullptr;
}

// #1192 — a constructor is NOT a member found by name lookup
// ([class.ctor.general]/2: "constructors do not have names ... a
// constructor is never found by name lookup"), and it is not inherited
// either: `using Base::Base` is its own mechanism and files nothing
// under the DERIVED name. It registers under the class's own name all
// the same, so `struct E4 : A<A<int>> { … }` looking `A` up from E4's
// class scope found A's THREE CONSTRUCTORS through the base walk, and
// — because a non-empty inherited hit stops the scope walk — never
// reached the class template `A` one scope further out. The resolver's
// phase-1 binding then saw three Function candidates, no Type, and
// left `A` unpinned in every `A<…>` head, including the one that is a
// template ARGUMENT (`A<A<int>>`) and travels into the instance key.
// The same rule as `is_invisible_dtor_entry` below, one special member
// over.
bool is_inherited_invisible_ctor_entry(const Declaration* d) {
    return d && d->ast_node
        && (d->ast_node->kind == NodeKind::CtorDef
            || d->ast_node->kind == NodeKind::CtorDecl);
}

// c3-r2 — a using-declaration whose nested-name-specifier names a
// class-template SPECIALIZATION (`using Base<T>::p_;`, `using
// Base<float>::p_;`) is registered by scope_builder's
// `apply_using_directive` with the PRIMARY template's member, because
// no instance exists at scope-build time. That entry stands for the
// member of the base the class actually has, and once that base's
// instance exists, it IS the instance's member — the #572 rule
// `collect_from_bases` already applies to the base walk ("once the
// instance exists, prefer it"). Left as the primary's, the entry sat
// NEXT TO the instance's same member that the base walk contributes
// (identity dedup cannot see they are one entity), so every use of a
// data member brought in by such a using-declaration answered two
// candidates and lowered to a Placeholder. Appends to `out` the
// instance's entries for `d` when `d` is a member of the primary of
// one of `cls`'s (transitive) class-template bases whose instance
// exists; returns false — `d` kept as is — otherwise (a dependent base
// inside a template body, an early resolve round, any other entry).
//
// w110 (#2122) — two generalisations, both about WHICH class the base
// instance is. (1) The entry may come from any PATTERN of the base's
// template, not only the primary's body: a using-declaration whose
// qualifier names a specialisation (`using sel<B>::F;` where `sel<B>`
// is instantiated from the partial specialisation `sel<H, T...>`, or
// `using sel<>::F;` naming the explicit `sel<>`) is registered with
// THAT pattern's members (scope_builder, through the one pick
// `specialization_for_template_id`), because the primary may declare
// no `F` at all (`template<class...> struct sel;`) or a different set;
// the instance exists only later and is built from the same pick.
// (2) What the entry denotes is the base instance's member set as
// qualified lookup finds it ([namespace.udecl]/1) — the instance's OWN
// set by the one producer (`append_class_own_entries`: its own
// declarations, then the members ITS using-declarations bring in, each
// mapped in turn), or its bases' set when it declares nothing — never
// the raw bucket: in an overload chain (libc++'s FUN(T_i): each level
// `using sel<T...>::F;` over the next) the raw bucket of the middle
// level holds the next level's PATTERN entry, which is no member of
// any class.
bool is_invisible_dtor_entry(const Declaration* d);
void append_class_own_entries(const Scope* s, const Declaration* owner,
                              const std::vector<Declaration*>& direct,
                              std::vector<Declaration*>& out);
void collect_from_bases(const Declaration* cls,
                        std::string_view name,
                        std::vector<Declaration*>& out,
                        std::unordered_set<const Declaration*>& seen,
                        bool& ambiguous, bool* undecided = nullptr,
                        bool qualifiers_only = false,
                        const SymbolTable* definition_st = nullptr,
                        bool* excluded = nullptr, bool inspect_primary_members = false);
// A class body that is a pattern of `primary`'s template: the
// primary's own body, or the body of one of its explicit / partial
// specialisations (scope_builder gives a specialisation's class scope
// `owning_decl` = the specialisation and splices its TemplateParams
// scope above it; an INSTANCE's class scope sits in a namespace).
bool is_template_pattern_body_of(const Scope* body,
                                 const Declaration* primary) {
    if (!primary || !scope_pred::is_class(body)
        || !scope_pred::is_template_params(body->parent)) {
        return false;
    }
    if (scope_pred::class_body_of_template_params(primary->introduced_scope)
        == body) {
        return true;
    }
    const Declaration* od = body->owning_decl;
    return od && od != primary && od->is_specialization
           && od->specialization_of == primary;
}
// #2133 — every using-declaration of `cls` (its own ClassBody) whose
// member component spells `member`, handed to `fn` as its qualifier
// (the nested-name-specifier's last component: `B<long>` of `using
// B<long>::operator[];`). An identifier's or a plain operator's
// spelling needs no SymbolTable (`simple_operator_name_text`); a
// conversion function / literal operator is never matched, so such a
// using-declaration takes the BaseSpec route below.
template <class Fn>
static void for_each_using_decl_of(const Declaration* cls,
                                   std::string_view member, Fn&& fn) {
    if (!cls || !cls->ast_node || member.empty()
        || cls->ast_node->kind != NodeKind::ClassDecl) {
        return;
    }
    for (const auto& c : cls->ast_node->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& u : c->children) {
            if (!u || u->kind != NodeKind::UsingDecl
                || u->keyword_id == KeywordId::Enum || u->children.empty()
                || !u->children[0]
                || u->children[0]->kind != NodeKind::QualifiedName) {
                continue;
            }
            const Node& qn = *u->children[0];
            if (qn.children.size() < 2 || !qn.children.back()
                || !qn.children[qn.children.size() - 2]) {
                continue;
            }
            const Node& leaf = *qn.children.back();
            const std::string_view spelled =
                leaf.kind == NodeKind::NameRef ? leaf.text
                                               : simple_operator_name_text(leaf);
            if (spelled.empty() || spelled != member) continue;
            fn(*qn.children[qn.children.size() - 2]);
        }
    }
}

// #2133 — the class TEMPLATE named `leaf` among `cls`'s (transitive)
// bases: the primary a BaseSpec records (CB-211), or the template an
// instance base was made from. Null when none.
static const Declaration* base_template_named(const Declaration* cls,
                                              std::string_view leaf,
                                              int depth = 0) {
    if (!cls || leaf.empty() || depth > 16) return nullptr;
    for (const Declaration* b : cls->bases) {
        if (!b) continue;
        const Declaration* p =
            (b->is_specialization && b->specialization_of)
                ? b->specialization_of : b;
        if (p->name == leaf
            && scope_pred::is_template_params(p->introduced_scope)) {
            return p;
        }
    }
    for (const Declaration* b : cls->bases) {
        if (const Declaration* p = base_template_named(b, leaf, depth + 1)) {
            return p;
        }
    }
    return nullptr;
}

// The member set qualified lookup finds for `member` in the class
// scope `inst` ([namespace.udecl]/1): its OWN set by the one producer
// (each of its own using-declarations mapped in turn), or its bases'
// merged set when it declares nothing. Constructors and destructors
// are no members found by name. Appended to `out`, distinct.
static bool append_qualified_member_set(Scope* inst,
                                        std::string_view member,
                                        std::vector<Declaration*>& out) {
    std::vector<Declaration*> found;
    const auto* hit = inst->find_direct(member);
    if (hit && !hit->empty()) {
        append_class_own_entries(inst, inst->owning_decl, *hit, found);
    } else if (inst->owning_decl) {
        std::unordered_set<const Declaration*> bseen;
        bool bamb = false;
        collect_from_bases(inst->owning_decl, member, found, bseen, bamb);
    }
    if (found.empty()) return false;
    for (Declaration* e : found) {
        if (is_invisible_dtor_entry(e)
            || is_inherited_invisible_ctor_entry(e)) {
            continue;
        }
        if (std::find(out.begin(), out.end(), e) == out.end()) {
            out.push_back(e);
        }
    }
    return true;
}

// #2133 — what `cls`'s using-declarations of `member` denote, ONE
// using-declaration at a time: each contributes the member set of the
// base instance ITS qualifier names (`using B<char>::operator[]; using
// B<double>::operator[];` contribute both instances' operators; `using
// M<T>::operator[];` contributes M<long>'s set, which M<long>'s own
// `using B<T>::operator[];` extends with B<long>'s — never a B<char>
// that is merely another base). Answers
//   Resolved  — at least one qualifier is a template-id and every
//               template-id qualifier named a filed instance;
//   Undecided — some template-id qualifier named nothing filed (a
//               dependent base, an early round);
//   None      — no template-id qualifier at all (a plain class base,
//               whose entries denote themselves, or a spelling this
//               layer cannot read).
enum class UsingSet { None, Resolved, Undecided };
static UsingSet using_declared_member_set(const Declaration* cls,
                                          std::string_view member,
                                          std::vector<Declaration*>& out) {
    bool any = false;
    bool undecided = false;
    std::vector<Declaration*> acc;
    for_each_using_decl_of(cls, member, [&](const Node& written) {
        // A qualifier that WRITES an alias (`using First = B<char>;
        // using First::f;`, a `typedef`) names what the alias names —
        // the #1283 gap 4i peel BaseSpecs use, through the resolver's
        // pin on the written name.
        NodePtr expanded;
        const Node* peeled = written_class(written, expanded);
        const Node& q = peeled ? *peeled : written;
        if (q.kind == NodeKind::NameRef || q.kind == NodeKind::QualifiedName) {
            // A class name: an instance the name is pinned to IS the
            // answer; a class template's own name (the injected-class-
            // name of a base, `using B::f;`) denotes the base's ONE
            // instance, and is undecided when the template is a base
            // more than once. A plain class names itself, and what it has
            // of a base `A<5>` is the member of that instance.
            const Declaration* d = q.resolved_decl;
            if (!d && q.kind == NodeKind::QualifiedName && !q.children.empty()
                && q.children.back()) {
                d = q.children.back()->resolved_decl;
            }
            if (!d || d->kind != DeclKind::Type || !d->introduced_scope) return;
            Scope* inst = nullptr;
            if (scope_pred::is_class(d->introduced_scope)) {
                inst = d->introduced_scope;
            } else if (scope_pred::is_template_params(d->introduced_scope)) {
                std::vector<Scope*> all;
                class_template_base_instance_scopes(cls, d, all);
                if (all.empty()) return;
                if (all.size() == 1) inst = all.front();
            } else {
                return;
            }
            any = true;
            if (!inst || !append_qualified_member_set(inst, member, acc)) {
                undecided = true;
            }
            return;
        }
        if (q.kind != NodeKind::TemplateId || q.children.empty()
            || !q.children[0]) {
            return;
        }
        const Node& head = *q.children[0];
        std::string_view leaf;
        if (head.kind == NodeKind::NameRef) {
            leaf = head.text;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty() && head.children.back()
                   && head.children.back()->kind == NodeKind::NameRef) {
            leaf = head.children.back()->text;
        }
        any = true;
        const Declaration* primary = class_template_primary(head);
        if (!primary) primary = base_template_named(cls, leaf);
        Scope* inst = primary ? written_template_id_instance_scope(q, primary)
                              : nullptr;
        if (!inst || !append_qualified_member_set(inst, member, acc)) {
            undecided = true;
        }
    });
    if (!any) return UsingSet::None;
    if (undecided) return UsingSet::Undecided;
    for (Declaration* e : acc) out.push_back(e);
    return UsingSet::Resolved;
}

// The BaseSpec route: the instance of the template `d` is a member of,
// found by walking `cls`'s bases. A template that is a base of one
// class MORE THAN ONCE (`D : B<char>, B<long>`) has no BaseSpec answer:
// which instance is a lookup question the using-declarations answer
// (above) or nothing does — taking the first BaseSpec bound the member
// to the wrong subobject's class silently, so that case stays
// undecided (the entry is kept as is, and its uses stay loud).
static bool map_through_base_specs(
        const Declaration* cls, const Declaration* d,
        std::vector<Declaration*>& out,
        std::unordered_set<const Declaration*>& seen) {
    if (!cls || !d) return false;
    for (Declaration* base : cls->bases) {
        if (!base || !seen.insert(base).second) continue;
        Scope* inst = nullptr;
        if (scope_pred::is_template_params(base->introduced_scope)) {
            const bool pattern =
                is_template_pattern_body_of(d->owning_scope, base);
            if (pattern) {
                std::vector<Scope*> all;
                class_template_base_instance_scopes(cls, base, all);
                if (all.size() > 1) return false;
            }
            inst = instantiated_base_scope(cls, base);
            if (inst && pattern) {
                return append_qualified_member_set(inst, d->name, out);
            }
        }
        const Declaration* next =
            (inst && inst->owning_decl) ? inst->owning_decl : base;
        if (map_through_base_specs(next, d, out, seen)) return true;
    }
    return false;
}

bool map_using_primary_member_to_instance(
        const Declaration* cls, const Declaration* d,
        std::vector<Declaration*>& out,
        std::unordered_set<const Declaration*>& seen) {
    if (!cls || !d) return false;
    // #2133 — `cls`'s own using-declarations decide first, whatever the
    // base order; the BaseSpec walk only when they name no template-id.
    switch (using_declared_member_set(cls, d->name, out)) {
        case UsingSet::Resolved:  return true;
        case UsingSet::Undecided: return false;
        case UsingSet::None:      break;
    }
    return map_through_base_specs(cls, d, out, seen);
}

// c3-r3 — the ONE rule for what an entry found DIRECTLY in a class
// scope denotes, shared by walk_chain's direct union and
// `collect_from_bases` so both sides of the union hand back one entity
// under one identity. An entry for a data member, a type or an enumerator that a using-declaration
// re-registered from a class-template PRIMARY (its owning scope is not
// the scope `s` it was found in, and is a template's class body)
// denotes the instantiated base's member once that base exists
// (map_using_primary_member_to_instance, rooted at `owner`, the class
// whose scope `s` is); every other entry denotes itself. No
// functions: a function entry is re-pinned onto the instance's method by
// the IR, and its position in the set is what overload_candidates.cpp's
// same-signature dedup ("first occurrence wins") and callable_select's
// [namespace.udecl]/14 merge read — moving the instance's `f(int)`
// into the using-declaration's slot let it beat the derived class's
// own same-signature `f(int)` (tree_interp/
// using_declaration_unhides_base_overload_set). Before r3 only the
// start class's direct entries were mapped, so a using-declaration
// CHAIN (`R2<T> : D<T>`, `using D<T>::v_`, D itself `using
// Base<T>::v_`) reached the union as `Base<long>::v_` from R2 and as
// the primary's `v_` from D<long>: two candidates for one member.
//
// time4 — `may_denote_other_entry` is that rule's gate on its own: when
// it is false the entry denotes itself, so a caller on a hot path can
// append `d` without the temporary vector (walk_chain's direct union ran
// a heap allocation and a scan of the whole union per entry, for the
// one data-member shape that is ever mapped).
bool may_denote_other_entry(const Scope* s, const Declaration* owner,
                            const Declaration* d) {
    return d && owner && !owner->bases.empty()
           && (d->kind == DeclKind::Variable || d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias
               || d->kind == DeclKind::Enumerator)
           && d->owning_scope != s
           && scope_pred::is_class(d->owning_scope)
           && scope_pred::is_template_params(d->owning_scope->parent);
}

void append_denoted_entries(const Scope* s, const Declaration* owner,
                            Declaration* d,
                            std::vector<Declaration*>& out) {
    if (may_denote_other_entry(s, owner, d)) {
        std::vector<Declaration*> mapped;
        std::unordered_set<const Declaration*> mseen;
        if (map_using_primary_member_to_instance(owner, d, mapped, mseen)) {
            for (Declaration* e : mapped) out.push_back(e);
            return;
        }
    }
    out.push_back(d);
}

// w2-r2 — the FUNCTION half of the c3-r3 rule. A using-declaration
// naming a member function of a class-template base (`using
// Base<T>::f;`, `using Base<int>::f;`) is registered by scope_builder
// with the PRIMARY's entries — no instance exists at scope-build time
// — so the class's own set holds the primary's `f`s, which the
// overload machinery cannot bind in an instance context. Before #1757
// that was invisible: walk_chain unioned the bases in unconditionally,
// and the base INSTANCE's overload set arrived that way. Now that the
// own set is the whole answer whenever it is non-empty
// ([class.member.lookup]/4-5), the using-declaration's entries must
// denote the instance's overload set themselves — else `f(7)` in
// `using Base<T>::f; int f(double);` silently binds the derived
// `f(double)`. Unlike the data-member mapping these are APPENDED AFTER
// the class's own entries, never spliced into the using-declaration's
// slot: [namespace.udecl]/15 — a derived member with the same
// signature hides the using-introduced one — is read by position
// (overload_candidates.cpp's same-signature dedup keeps the FIRST; see the c3-r3
// note on `may_denote_other_entry`), so the derived declarations must
// stay ahead of the instance's. `own` is the scope's direct bucket;
// each instance entry is appended once.
bool is_using_primary_function_entry(const Scope* s,
                                     const Declaration* owner,
                                     const Declaration* d) {
    return d && owner && !owner->bases.empty()
           && d->kind == DeclKind::Function
           && d->owning_scope != s
           && scope_pred::is_class(d->owning_scope)
           && scope_pred::is_template_params(d->owning_scope->parent);
}

void append_using_function_instances(
        const Scope* s, const Declaration* owner,
        const std::vector<Declaration*>& own,
        std::vector<Declaration*>& out,
        std::vector<const Scope*>* mapped_primaries = nullptr) {
    const Scope* mapped_from = nullptr;
    for (Declaration* d : own) {
        if (!is_using_primary_function_entry(s, owner, d)) continue;
        // Every entry of one using-declaration maps to the same
        // instance bucket; map each distinct primary class once.
        if (d->owning_scope == mapped_from) continue;
        std::vector<Declaration*> mapped;
        std::unordered_set<const Declaration*> mseen;
        if (!map_using_primary_member_to_instance(owner, d, mapped, mseen)) {
            continue;
        }
        mapped_from = d->owning_scope;
        if (mapped_primaries) mapped_primaries->push_back(d->owning_scope);
        for (Declaration* e : mapped) {
            bool dup = false;
            for (Declaration* q : out) {
                if (q == e) { dup = true; break; }
            }
            if (!dup) out.push_back(e);
        }
    }
}

// w10 (#1788 #1791) — THE class's own lookup set for a name, built from
// the class scope's direct bucket `direct` in ONE place for every
// consumer: walk_chain's class-scope arm, `collect_from_bases` (a base
// that declares the name), and member ACCESS (overload_calls.cpp's
// member-call resolver, through the public `class_own_member_set`).
// Three rules, in order:
//   1. the class's OWN declarations first, every using-declaration-
//      introduced member FUNCTION after them. [namespace.udecl]/15: a
//      derived member with the same name, parameter-type-list,
//      cv-qualification and ref-qualifier HIDES the using-introduced
//      one — whatever the order the two were written in. The set is
//      read by position (overload_candidates.cpp's same-signature dedup keeps the
//      FIRST, see the c3-r3 note on `may_denote_other_entry`), so
//      putting the own declarations first is what makes the rule hold;
//      a using-introduced function of a DIFFERENT signature stays.
//      Before, the bucket's DECLARATION order was the set's order and
//      `struct D : A { using A::f; int f(int); }` bound `f(1)` to A::f;
//   2. each entry as the entity it denotes (append_denoted_entries);
//   3. the using-declared functions of a class-template base as the
//      base INSTANCE's overload set, after all of the above
//      (append_using_function_instances), IN PLACE OF the primary's
//      entries once that instance exists.
bool is_using_introduced_function(const Scope* s, const Declaration* d) {
    return d && d->kind == DeclKind::Function
           && scope_pred::is_class(s)
           && d->owning_scope && d->owning_scope != s
           && scope_pred::is_class(d->owning_scope);
}

void append_class_own_entries(const Scope* s, const Declaration* owner,
                              const std::vector<Declaration*>& direct,
                              std::vector<Declaration*>& out) {
    auto push = [&](Declaration* d) {
        // time4 — an entry that denotes itself is appended as is: the
        // dedup below never fires for `e == d`, so the temporary
        // vector and the scan of the set so far were pure cost.
        if (!may_denote_other_entry(s, owner, d)) {
            out.push_back(d);
            return;
        }
        std::vector<Declaration*> denoted;
        append_denoted_entries(s, owner, d, denoted);
        for (Declaration* e : denoted) {
            bool dup = false;
            for (Declaration* q : out) {
                if (e != d && q == e) { dup = true; break; }
            }
            if (!dup) out.push_back(e);
        }
    };
    bool any_introduced = false;
    for (Declaration* d : direct) {
        if (is_using_introduced_function(s, d)) {
            any_introduced = true;
            continue;
        }
        push(d);
    }
    if (!any_introduced) return;
    // Rule 3 first into its own vector: a using-declared function of a
    // class-template base whose instance exists DENOTES the instance's
    // member — the PRIMARY's entry scope_builder registered is no
    // member of this class, so it leaves the set when its instance
    // set is known (left in, it tied the instance's same-signature
    // entry and member access `d.f(7)` pinned nothing, #1791).
    std::vector<Declaration*> instances;
    std::vector<const Scope*> mapped_primaries;
    append_using_function_instances(s, owner, direct, instances,
                                    &mapped_primaries);
    for (Declaration* d : direct) {
        if (!is_using_introduced_function(s, d)) continue;
        if (is_using_primary_function_entry(s, owner, d)
            && std::find(mapped_primaries.begin(), mapped_primaries.end(),
                         d->owning_scope)
                   != mapped_primaries.end()) {
            continue;
        }
        push(d);
    }
    for (Declaration* e : instances) {
        if (std::find(out.begin(), out.end(), e) == out.end()) {
            out.push_back(e);
        }
    }
}

// [class.member.lookup]/3-7 — THE member-name lookup in a class's
// bases, the one model every class walk asks (walk_chain's class arm,
// the qualified step `D::x`, overload_calls.cpp's member-call resolver and
// the remaining `collect_class_base_members` readers).
//
// The standard's lookup set S(f, C) is a DECLARATION set plus a
// SUBOBJECT set. If C declares f, S is C's own declarations (a
// using-declaration contributes the members it designates) with the
// one subobject C; otherwise S is the MERGE of S(f, Bi) over C's
// direct bases, in order: a set whose subobjects are all base-class
// subobjects of the accumulated set's adds nothing (DOMINANCE, /6.1),
// the reverse replaces the accumulator (/6.2), different declaration
// sets make the merge INVALID (ambiguous, /6.3), and equal ones union
// their subobjects (/6.4 — so a static member, a type or an enumerator
// reached along two paths is NOT ambiguous, [class.member.lookup]/9
// note).
//
// A subobject is identified the way [class.mi] lays them out: a
// non-virtual chain from the complete class is its path of base
// indices; anything below a VIRTUAL edge is anchored at that virtual
// base's class (one shared subobject), plus its non-virtual path below
// it. X is a base-class subobject of Y when both share an anchor and
// Y's path is a prefix of X's, or when X sits below a virtual base V
// and Y's class has V as a virtual base.
//
// Each base contributes through ITS OWN BaseSpec: two instances of one
// class template (`D : B<char>, B<long>`) are two bases, where the old
// `seen` guard keyed on the PRIMARY's Declaration visited only the
// first (#2158). `out` receives the result's declarations (appended,
// deduplicated); `ambiguous` is set for an invalid set. `seen` is no
// longer used for pruning (a virtual base reached twice is the SAME
// subobject by the identity above, which is what it approximated).
//
// What is NOT decided here: a non-static member found in two
// subobjects of the SAME class (a non-virtual diamond) is a VALID
// lookup set ([class.member.lookup]/6.4); the error is the ambiguous
// object conversion of [expr.ref], which the IR's member lookup counts
// subobjects for (#528 [P5c]).
namespace member_lookup {

struct SubobjectId {
    const Declaration* anchor = nullptr;  // null = the complete class
    std::vector<std::uint32_t> path;      // base indices below the anchor
    const Declaration* cls = nullptr;     // the subobject's class
};

struct BaseEdge {
    Declaration* base = nullptr;          // as recorded in `bases`
    Scope* scope = nullptr;               // the scope its members live in
    const Declaration* cls = nullptr;     // the class that scope is
    bool primary_scope = false;           // an UNINSTANTIATED primary body
    bool is_virtual = false;
};

struct LookupSet {
    std::vector<Declaration*> decls;
    std::vector<SubobjectId> subobjects;
    bool invalid = false;
    // H6 r2 — some base below was UNKNOWN (a null `bases` slot: a base
    // scope_builder could not name or resolve; or a spec list that does
    // not line up with `bases`). Its members may hide, dominate or
    // join the set, so an invalid verdict is not provable: readers that
    // only give up keep doing so, but no diagnostic may be built on it.
    bool undecided = false;
    bool empty() const { return subobjects.empty(); }
};

// C's direct bases, each through its own BaseSpec when the spec list
// lines up with `bases` (scope_builder pushes one slot per named spec).
// False when the BaseSpec list does not line up with `bases` (the
// virtual flags and per-spec instances are then unknown).
bool direct_bases(const Declaration* cls, std::vector<BaseEdge>& out) {
    if (!cls) return true;
    SmallVec<const Node*, 4> specs;
    base_specs_of(cls, specs);
    const bool aligned = specs.size() == cls->bases.size();
    for (std::size_t i = 0; i < cls->bases.size(); ++i) {
        Declaration* base = cls->bases[i];
        BaseEdge e;
        e.base = base;
        if (base) {
            e.scope = base->introduced_scope;
            e.cls = base;
            if (aligned && specs[i]) {
                e.is_virtual = specs[i]->int_value == 1;
            }
            // A class-template base (`struct TD : TBase<int>`) is
            // recorded as the PRIMARY template's Declaration
            // (scope_builder's CB-211 base lambda), whose
            // `introduced_scope` is the TemplateParams wrapper. Once
            // the instance exists, its members are substituted and
            // every DeclKind is safe to inherit (#572); before, the
            // primary's body is read for FUNCTIONS only (#543 — a
            // data member's dependent initialiser would Placeholder,
            // tree_interp/static_member_from_template_base).
            if (e.scope && scope_pred::is_template_params(e.scope)) {
                Scope* const inst = aligned && specs[i] ? base_spec_instance_scope(*specs[i], base)
                                                        : instantiated_base_scope(cls, base);
                if (inst) {
                    e.scope = inst;
                } else if (Scope* body =
                               scope_pred::class_body_of_template_params(
                                   e.scope)) {
                    e.scope = body;
                    e.primary_scope = true;
                } else {
                    e.scope = nullptr;
                }
            }
            if (e.scope && e.scope->owning_decl) e.cls = e.scope->owning_decl;
        }
        out.push_back(e);
    }
    return aligned;
}

Scope* own_or_base_scope(const Declaration* cls, const Declaration* named, int depth) {
    if (!cls || !named || depth > 64) return nullptr;
    if (cls == named) return cls->introduced_scope;
    std::vector<BaseEdge> edges;
    direct_bases(cls, edges);
    for (const BaseEdge& e : edges) {
        if (e.base && (e.base == named || e.cls == named)) return e.scope;
        if (Scope* s = own_or_base_scope(e.cls, named, depth + 1)) return s;
    }
    return nullptr;
}

// Does `n`, written in the class scope `at`, name a template parameter?
bool names_template_param(const Node& n, const Scope* at) {
    if (n.kind == NodeKind::NameRef) {
        if (n.is_dependent) return true;
        for (const Scope* s = at; s; s = s->parent)
            if (s->find_direct(n.text)) return s->kind == ScopeKind::TemplateParams;
        return false;
    }
    for (const auto& c : n.children)
        if (c && names_template_param(*c, at)) return true;
    return false;
}

// A member `name` of a base of `cls` that is not instantiated yet, as the
// template or the specialization the base names declares it; null when there is
// none, with `unknown` set when a base of such a template is a type of its
// arguments. A dependent base of the template `cls` is not searched ([temp.dep]/3).
// `path`: the bases from the member's class out to `cls`, a null type where the
// class is not decided, or is a partial specialization with the member in a base.
const Declaration* uninstantiated_base_member(SymbolTable& st, const Declaration* cls,
                                              std::string_view name, int depth, bool& unknown,
                                              std::vector<BaseStep>* path = nullptr,
                                              bool of_specialization = false, bool unqualified = false) {
    if (!cls || depth > 64) return nullptr;
    std::vector<BaseEdge> edges;
    if (!direct_bases(cls, edges)) {
        if (depth > 0) unknown = true;
        return nullptr;
    }
    SmallVec<const Node*, 4> specs;
    base_specs_of(cls, specs);
    auto member_of = [&](Scope* in) -> const Declaration* {
        if (in && scope_pred::is_template_params(in))
            in = scope_pred::class_body_of_template_params(in);
        const auto* own = in ? in->find_direct(name) : nullptr;
        return own && !own->empty() ? own->front() : nullptr;
    };
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const BaseEdge& e = edges[i];
        const Node* id = specs[i] && !specs[i]->children.empty()
            ? specs[i]->children[0].get() : nullptr;
        const bool dependent = id && names_template_param(*id, cls->introduced_scope);
        if (!e.base || !e.scope) {
            if (depth > 0 && dependent) unknown = true;
            continue;
        }
        if (depth == 0 && e.primary_scope && dependent) continue;
        if (unqualified && specs[i] && st.base_spec_was_dependent(specs[i])) continue;
        const Declaration* base = e.cls;
        bool partial = false;
        BaseStep step{id, e.primary_scope ? e.base : nullptr,
                      cls->introduced_scope ? cls->introduced_scope->parent : nullptr};
        if (e.primary_scope) {
            const auto& specializations = st.specializations_of(e.base);
            if (id && id->kind == NodeKind::QualifiedName && !id->children.empty())
                id = id->children.back().get();
            SpecMatch pick;
            bool decided = specializations.empty();
            if (!decided && !dependent && id && id->kind == NodeKind::TemplateId
                && id->children.size() > 1) {
                std::vector<const Node*> args;
                for (const auto& a : id->children[1]->children) args.push_back(a.get());
                pick = select_specialization(st, *e.base, args);
                decided = !pick.undecided && !pick.ambiguous && !pick.constraint_undecided;
            }
            Scope* in = e.scope;
            if (decided && pick.spec) {
                base = pick.spec;
                in = pick.spec->introduced_scope;
                if (in && scope_pred::is_template_params(in))
                    in = scope_pred::class_body_of_template_params(in);
                if (in && in->owning_decl) base = in->owning_decl;
                partial = !pick.spec_mapping.empty() || !pick.spec_pack_mapping.empty();
            }
            step.undecided = !decided;
            if (const Declaration* d = member_of(in)) {
                if (path) path->push_back(step);
                return d;
            }
            for (const Declaration* spec : specializations) {
                if (decided) break;
                if (const Declaration* d = spec ? member_of(spec->introduced_scope) : nullptr) {
                    if (path) path->push_back({nullptr, step.tmpl, nullptr});
                    return d;
                }
            }
        }
        // Ordinary lookup reads the bases of the primary template instead.
        const Declaration* const own = e.primary_scope ? nullptr : member_of(e.scope);
        if (own && !of_specialization) continue;   // it hides those of the bases of `e.cls`
        if (own) {
            if (path) path->push_back(step);
            return own;
        }
        if (const Declaration* d = uninstantiated_base_member(st, base, name, depth + 1, unknown, path,
                                                              of_specialization || base != e.cls)) {
            // The bases of a partial specialization are written in its parameters.
            if (partial) step.type = nullptr;
            if (path) path->push_back(step);
            return d;
        }
    }
    return nullptr;
}

bool has_virtual_base(const Declaration* cls, const Declaration* v,
                      int depth) {
    if (!cls || depth > 64) return false;
    std::vector<BaseEdge> edges;
    direct_bases(cls, edges);
    for (const BaseEdge& e : edges) {
        if (!e.cls) continue;
        if (e.is_virtual && e.cls == v) return true;
        if (has_virtual_base(e.cls, v, depth + 1)) return true;
    }
    return false;
}

// Is X a base-class subobject of (or the same subobject as) Y?
bool is_base_subobject_of(const SubobjectId& x, const SubobjectId& y) {
    if (x.anchor == y.anchor && y.path.size() <= x.path.size()
        && std::equal(y.path.begin(), y.path.end(), x.path.begin())) {
        return true;
    }
    return x.anchor && has_virtual_base(y.cls, x.anchor, 0);
}

bool all_based_in(const std::vector<SubobjectId>& xs,
                  const std::vector<SubobjectId>& ys) {
    for (const SubobjectId& x : xs) {
        bool found = false;
        for (const SubobjectId& y : ys) {
            if (is_base_subobject_of(x, y)) { found = true; break; }
        }
        if (!found) return false;
    }
    return true;
}

bool same_decls(const std::vector<Declaration*>& a,
                const std::vector<Declaration*>& b) {
    if (a.size() != b.size()) return false;
    for (Declaration* d : a) {
        if (std::find(b.begin(), b.end(), d) == b.end()) return false;
    }
    return true;
}

void append_unique(std::vector<Declaration*>& to,
                   const std::vector<Declaration*>& from) {
    for (Declaration* d : from) {
        if (std::find(to.begin(), to.end(), d) == to.end()) to.push_back(d);
    }
}

// [class.member.lookup]/6.
void merge(LookupSet& s, LookupSet&& si) {
    const bool undecided = s.undecided || si.undecided;
    if (si.empty()) { s.undecided = undecided; return; }
    if (s.empty()) { s = std::move(si); s.undecided = undecided; return; }
    if (all_based_in(si.subobjects, s.subobjects)) {
        s.undecided = undecided;
        return;
    }
    if (all_based_in(s.subobjects, si.subobjects)) {
        s = std::move(si);
        s.undecided = undecided;
        return;
    }
    if (s.invalid || si.invalid || !same_decls(s.decls, si.decls)) {
        s.invalid = true;
        append_unique(s.decls, si.decls);
    }
    for (SubobjectId& o : si.subobjects) s.subobjects.push_back(std::move(o));
    s.undecided = undecided;
}

LookupSet lookup_in_bases(const Declaration* cls, std::string_view name,
                          const SubobjectId& self, int depth, bool qualifiers_only,
                          const SymbolTable* definition_st = nullptr,
                          bool* excluded = nullptr, bool inspect_primary_members = false);

// S(f, C) for a base subobject `self` of class `e.cls`.
LookupSet lookup_in_base(const BaseEdge& e, std::string_view name,
                         const SubobjectId& self, int depth, bool qualifiers_only,
                         bool inspect_primary_members) {
    LookupSet s;
    // Whether the base declares `name` itself (#1757): read before any
    // filter — a data member of a class-template PRIMARY is not
    // contributed but still hides; a ctor / dtor entry is not a name;
    // the injected-class-name is ([class.pre]/2) and is not in
    // `by_name`, so the base's own name counts.
    bool declares = e.base && e.base->name == name;
    if (declares) {
        // An inherited injected-class-name denotes the base type,
        // including its concrete instance once that scope exists.
        Declaration* injected = e.scope && e.scope->owning_decl
            ? e.scope->owning_decl : const_cast<Declaration*>(e.base);
        if (injected) s.decls.push_back(injected);
    }
    if (e.scope) {
        if (const auto* hit = e.scope->find_direct(name)) {
            for (const Declaration* d : *hit) {
                if (d && (!qualifiers_only || qualifier_declaration(d))
                    && !is_invisible_dtor_entry(d)
                    && !is_inherited_invisible_ctor_entry(d)) {
                    declares = true;
                    break;
                }
            }
            // The base's own set by the ONE rule (w10,
            // append_class_own_entries: own declarations ahead of the
            // using-introduced functions, each entry as the entity it
            // denotes); the owner is the class whose scope this is —
            // the instance once it exists.
            std::vector<Declaration*> denoted;
            const Declaration* owner =
                e.scope->owning_decl ? e.scope->owning_decl : e.base;
            if (e.primary_scope && !inspect_primary_members) {
                std::vector<Declaration*> fns;
                for (Declaration* d : *hit) {
                    if (d && d->kind == DeclKind::Function) fns.push_back(d);
                }
                append_class_own_entries(e.scope, owner, fns, denoted);
            } else {
                append_class_own_entries(e.scope, owner, *hit, denoted);
            }
            for (Declaration* d : denoted) {
                // #1192 — a base's constructors are not inherited names, and its destructor is `~B`.
                if (is_inherited_invisible_ctor_entry(d) || is_invisible_dtor_entry(d)
                    || (qualifiers_only && !qualifier_declaration(d))) continue;
                if (std::find(s.decls.begin(), s.decls.end(), d)
                    == s.decls.end()) {
                    s.decls.push_back(d);
                }
            }
        }
    }
    if (declares) {
        // A declaring class whose set contributes nothing (a primary's
        // data member) hides its bases and
        // adds no member: an EMPTY set, as before.
        if (!s.decls.empty()) s.subobjects.push_back(self);
        return s;
    }
    return lookup_in_bases(e.cls, name, self, depth + 1, qualifiers_only,
                           nullptr, nullptr, inspect_primary_members);
}

LookupSet lookup_in_bases(const Declaration* cls, std::string_view name,
                          const SubobjectId& self, int depth, bool qualifiers_only,
                          const SymbolTable* definition_st, bool* excluded,
                          bool inspect_primary_members) {
    LookupSet s;
    if (!cls || depth > 64) return s;
    std::vector<BaseEdge> edges;
    if (!direct_bases(cls, edges)) s.undecided = true;
    SmallVec<const Node*, 4> specs;
    if (definition_st) base_specs_of(cls, specs);
    for (std::uint32_t i = 0; i < edges.size(); ++i) {
        const BaseEdge& e = edges[i];
        // Only this lexical class's direct edges are excluded. Once a
        // non-dependent base is entered, its complete member set applies.
        if (definition_st && specs.size() == edges.size() && specs[i]
            && (definition_st->base_spec_was_dependent(specs[i])
                || tree_has_dependent_name_ref(*specs[i]))) {
            if (excluded) *excluded = true;
            continue;
        }
        // An unknown base (null slot) or one whose members cannot be
        // read: the merge below is decided without it — UNDECIDED.
        if (!e.base || !e.scope) {
            s.undecided = true;
            continue;
        }
        SubobjectId child;
        child.cls = e.cls;
        if (e.is_virtual) {
            child.anchor = e.cls;
        } else {
            child.anchor = self.anchor;
            child.path = self.path;
            child.path.push_back(i);
        }
        merge(s, lookup_in_base(e, name, child, depth, qualifiers_only, inspect_primary_members));
    }
    return s;
}

}  // namespace member_lookup

void collect_from_bases(const Declaration* cls,
                        std::string_view name,
                        std::vector<Declaration*>& out,
                        std::unordered_set<const Declaration*>& seen,
                        bool& ambiguous, bool* undecided, bool qualifiers_only,
                        const SymbolTable* definition_st, bool* excluded,
                          bool inspect_primary_members) {
    (void)seen;
    if (!cls) return;
    member_lookup::SubobjectId root;
    root.cls = cls;
    member_lookup::LookupSet s =
        member_lookup::lookup_in_bases(cls, name, root, 0, qualifiers_only, definition_st, excluded, inspect_primary_members);
    // An invalid set is "give up" for every reader (as before); only a
    // DIAGNOSTIC needs it proven, which an undecided walk is not.
    if (s.invalid) ambiguous = true;
    if (undecided && s.undecided) *undecided = true;
    member_lookup::append_unique(out, s.decls);
}

// Appends what `found` has for the translation unit `tu` and `out` has not. A name with hundreds of
// functions (`operator==` of `std`) is asked for all the time: its functions get the number of the search.
void append_unseen(const std::vector<Declaration*>& found, std::vector<Declaration*>& out, std::uint32_t tu) {
    if (found.size() <= 16) {
        for (Declaration* const d : found)
            if (visible_in_tu(d, tu) && std::find(out.begin(), out.end(), d) == out.end()) out.push_back(d);
        return;
    }
    static thread_local std::uint32_t search = 0;
    if (++search == 0) search = 1;
    for (const Declaration* const d : out) d->found_by_search = search;
    for (Declaration* const d : found) {
        if (d->found_by_search == search || !visible_in_tu(d, tu)) continue;
        d->found_by_search = search;
        out.push_back(d);
    }
}

// #2174: qualified namespace lookup includes every named inline child,
// even when the enclosing namespace already declares the name. Keep the
// union in the caller's frame: alias_target_scope can reenter lookup while
// the caller is iterating it (#387). Unnamed namespaces are using-directive
// nominees, not part of this direct set; Scope stores them in the same
// child list for its older first-hit lookup. For an unqualified name they
// belong to it: such a nominee is found as if it was declared in `ns`
// ([namespace.udir]/2), and hides nothing there.
void append_named_inline_members(const Scope* ns, std::string_view name,
                                 std::vector<Declaration*>& out,
                                 std::uint32_t tu, bool unnamed_too = false) {
    auto own = ns->by_name.find(name);
    if (own != ns->by_name.end()) append_unseen(own->second, out, tu);
    for (const Scope* child : ns->inline_namespace_children) {
        if (child && (unnamed_too || !child->is_unnamed_namespace))
            append_named_inline_members(child, name, out, tu, unnamed_too);
    }
}

const std::vector<Declaration*>* qualified_direct_members(
    const Scope* scope, std::string_view name,
    std::vector<Declaration*>& storage, std::uint32_t tu) {
    if (!scope_pred::is_namespace_like(scope)
        || scope->inline_namespace_children.empty())
        return scope->find_direct(name);
    // A declaration invisible in this TU hides nothing.
    append_named_inline_members(scope, name, storage, tu);
    if (!storage.empty()) return &storage;
    // An unnamed child is a nominee of its own using-directive, found
    // beside the other nominees (`collect_from_using_directives`).
    return nullptr;
}

// [namespace.qual]: qualified lookup of `N::name` searches N's own
// declarations first and, on a miss, the namespaces nominated by the
// using-directives in N — transitively, since a nominated namespace's
// own using-directives are considered in turn. `seen` guards against
// a using-directive cycle (`namespace A { using namespace B; }` +
// `namespace B { using namespace A; }`) and against reaching one
// namespace through two paths. `out` is appended in declaration order
// and deduplicated by Declaration identity, matching the shape
// `walk_chain` builds for the unqualified case.
//
// The recursion is per-directive gated (#513): [namespace.qual] defines
// S(X, m) as X's OWN declaration set whenever that set is non-empty, and
// only otherwise as the union of S(Ni, m) over the namespaces Ni that X
// nominates. So a nominated namespace that declares the name itself
// HIDES whatever its own using-directives would have contributed —
// descending unconditionally leaks the hidden declarations back into the
// candidate set, where overload ranking can prefer one of them. Sibling
// directives are still independent: `using namespace A; using namespace B;`
// unions S(A) and S(B), and B's subtree is searched even when A hit.
bool visible_before(const Scope*, const Declaration*,
                                std::uint32_t, std::uint32_t);
void push_tu_directives(const Scope*, std::uint32_t, std::uint32_t,
                        std::vector<const Scope*>&);

void collect_from_using_directives(const Scope* ns,
                                   std::string_view name,
                                   std::vector<Declaration*>& out,
                                   std::unordered_set<const Scope*>& seen,
                                   std::uint32_t tu, std::uint32_t order = 0) {
    if (!ns) return;
    // Inline children participate in the enclosing namespace's lookup,
    // including their directives when the complete direct set is empty.
    for (const Scope* child : ns->inline_namespace_children) {
        if (child && !child->is_unnamed_namespace && seen.insert(child).second)
            collect_from_using_directives(child, name, out, seen, tu, order);
    }
    std::vector<const Scope*> nominees;
    push_tu_directives(ns, tu, order, nominees);
    for (const Scope* child : ns->inline_namespace_children)
        if (child && child->is_unnamed_namespace) nominees.push_back(child);
    for (const Scope* ud : nominees) {
        if (!ud) continue;
        if (!seen.insert(ud).second) continue;
        std::vector<Declaration*> direct_storage;
        const auto* hit = qualified_direct_members(ud, name, direct_storage, tu);
        bool visible_hit = false;
        if (hit) {
            for (Declaration* d : *hit) {
                if (!visible_in_tu(d, tu) || !visible_before(ud, d, tu, order)) continue;
                visible_hit = true;
                bool dup = false;
                for (Declaration* e : out) {
                    if (e == d) { dup = true; break; }
                }
                if (!dup) out.push_back(d);
            }
        }
        if (visible_hit) continue;  // ud's own declarations hide its nominees
        collect_from_using_directives(ud, name, out, seen, tu, order);
    }
}

// A function cannot hide a declaration in another namespace in a
// qualified union. A class tag and function in the SAME namespace keep
// the ordinary tag-hiding rule. All-function sets belong to overload ranking.
bool qualified_mixed_ambiguity(const std::vector<const Declaration*>& set) {
    for (const Declaration* f : set) {
        if (!f || f->kind != DeclKind::Function) continue;
        for (const Declaration* d : set) {
            if (!d || d->kind == DeclKind::Function) continue;
            if (d->kind == DeclKind::Variable || d->kind == DeclKind::Enumerator)
                return true;
            if (d->owning_scope && f->owning_scope && d->owning_scope != f->owning_scope)
                return true;
        }
    }
    return false;
}

// Walk the scope chain upward, returning a union of direct hits,
// using-directive hits, and (for class scopes) hits in the
// transitive base-class chain. First level with any match stops the
// walk per [basic.scope.scope]'s "earliest enclosing scope with the
// name" rule.
//
// C++ [basic.lookup.unqual]/2 + [namespace.udir]/2 + [class.member.
// lookup]: the union at a given scope spans (a) direct declarations
// in `by_name`, (b) for namespace scopes, names visible through
// each `using_directives` target, and (c) for class scopes, names
// inherited (transitively) from public bases. Ambiguity from
// distinct base paths surfaces as `LookupResult::is_ambiguous` via
// the `ambiguous_out` parameter.
//
// The returned pointer is either a stable `Scope::by_name` bucket or
// a pointer into the caller-owned `scratch` — valid exactly as long as
// that `WalkScratch` lives, and unaffected by nested walks.

// [class.dtor]/1 — a destructor has no name and is never found by
// name lookup. cpplet registers dtors in the class scope under the
// BARE class name (scope_builder's register_ctor_or_dtor skips the
// `~` decoration) so the kind-aware paths (`p->~T()` pseudo-dtor
// member calls) can reach them via find_direct; ordinary lookup must
// treat those entries as invisible. Without this, inside the class —
// any member body, or a member of a NESTED class — the bare class
// name resolved to the DESTRUCTOR before the walk ever reached the
// class's own declaration: `Task{h}` inside `promise_type::
// get_return_object` lowered to a call to ~Task, which is how every
// coroutine_handle::from_promise round-trip died (#617).
bool is_invisible_dtor_entry(const Declaration* d) {
    return d && d->ast_node
        && (d->ast_node->kind == NodeKind::DtorDef
            || d->ast_node->kind == NodeKind::DtorDecl);
}

// #1397 — the filter on the `Scope::lambda_enclosing` edge (scope.h).
// A lambda body IS in the scope of the block it is written in, so every
// block-scope declaration must be reachable from the hoisted closure —
// EXCEPT the ones an unqualified use would have to CAPTURE first: an
// automatic local variable or an enclosing function's parameter. Those
// have no storage in the closure (only a capture FIELD does, and that
// field is found one scope earlier, in the closure's own class scope),
// so surfacing them here would turn an ill-formed uncaptured use into a
// silent read of a frame slot that isn't there. A `static` /
// `thread_local` / `constexpr` local needs no capture
// ([expr.prim.lambda.capture]/8-9), and neither does a type, an
// enumerator, a function or a namespace — those all cross.
//
// The question is only ever asked of a BLOCK or FUNCTION scope past the
// edge (`capture_filtered` below). The block chain re-joins the same
// namespace the closure was parked in, so the walk reaches the namespace
// and global scopes a SECOND time through it — a namespace-scope
// variable is also `DeclKind::Variable` and needs no capture, and
// filtering it there would make every global unreachable from a
// captureless lambda.
//
// #3136 — nor does a `const`, non-volatile variable of INTEGRAL type with
// an initializer: it is usable in constant expressions ([expr.const]/4
// when the initializer is constant), so reading it in the lambda is an
// lvalue-to-rvalue conversion that is no odr-use ([basic.def.odr]/5) and
// needs no capture ([expr.prim.lambda.capture]/7); the lowerer folds the
// read to the initializer's value. A non-constant initializer makes the
// use ill-formed, and the fold then fails loudly.
bool const_integral_with_initializer(const Declaration* d) {
    const Node* vd = d->ast_node;
    if (!vd || vd->kind != NodeKind::VarDecl || vd->children.size() < 3
        || !vd->children[0] || !vd->children[2]) return false;
    bool is_const = false;
    const Node* t = vd->children[0].get();
    for (; t && t->kind == NodeKind::QualifiedType;
         t = t->children.empty() ? nullptr : t->children[0].get()) {
        if (t->keyword_id == KeywordId::Volatile) return false;
        if (t->keyword_id == KeywordId::Const) is_const = true;
    }
    return is_const && t && semantics::int_kind_of(*t).has_value();
}

bool crossing_needs_capture(const Declaration* d) {
    if (!d) return false;
    if (d->kind != DeclKind::Variable) return false;
    // `using ns::v;` in the block.
    if (d->owning_scope && scope_pred::is_namespace_like(d->owning_scope)) return false;
    return !d->is_static_local && !d->is_constexpr
        && !const_integral_with_initializer(d);
}

// The scope kinds whose declarations a lambda would have to capture:
// block locals and function parameters. Everything else past the edge
// (namespace, global, class) is reached exactly as it was before.
bool capture_filtered(const Scope* s) {
    return s->kind == ScopeKind::Block || s->kind == ScopeKind::Function;
}

// #1716 — [namespace.udir]/2-4, the one using-directive rule of the
// unqualified walk. A using-directive in scope `t` nominating `N` makes
// N's names visible "as if they were declared in the nearest enclosing
// namespace which contains both the using-directive and the nominated
// namespace" (/2), and directives are transitive: N's own directives
// act as if they appeared in `t` too (/4). So the walk COLLECTS each
// scope's directives (and, through a seen-set, their nominees' directives)
// into `ud_pending` as it passes the scope, and ATTACHES a pending
// nominee at the first namespace-like scope on the walk — `t` itself when
// it is a namespace — that encloses it: the names join that scope's
// union there, after every inner scope (a block, `N`'s hiding sibling
// declared in an enclosing namespace, …) has been searched. A scope with
// no parent that is not a namespace (a detached chain) attaches whatever
// is still pending, so no nominee is dropped. Two nominees declaring the
// same name land in one union — the ambiguity of /6 stays visible.
// #1759 — a directive another TU wrote in a scope `--program` shares
// nominates nothing for the asking TU.
// Imports carry their own point of declaration: the nominated function
// may have been declared much earlier in another namespace. An unstamped
// origin is conservatively visible, matching declaration-order filtering.
bool using_origin_visible(const Scope* s, const Declaration* declaration,
                           const Scope* nominated, std::uint32_t tu,
                           std::uint32_t order) {
    if (!order || scope_pred::is_class(s)) return true;
    bool recorded = false;
    for (const auto& origin : s->using_origins) {
        if (origin.declaration != declaration || origin.nominated != nominated) continue;
        recorded = true;
        if ((!tu || !origin.tu || origin.tu == tu)
            && (!origin.order || origin.order < order)) return true;
    }
    return !recorded;
}

// [basic.scope.pdecl] — where `d` is declared: its FIRST declaration's
// position. A forward-declared class and an `extern` variable are
// declared there, not at the body / definition `ast_node` was re-pointed
// to (#2612, `Declaration::first_decl_order`). 0 = unpositioned.
//
// #3076 — a VARIABLE's point of declaration follows its declarator
// ([basic.scope.pdecl]/1), not the start of its declaration: the
// decl-specifier of `decltype(b) b = 7;` numbers below the new `b`'s
// name, so its operand still names an outer `b` (it bound the new one,
// whose type was then defined in terms of itself, and lowering never
// returned). The initializer numbers above the name, so `int x = x;`
// still finds the new `x`.
std::uint32_t point_of_declaration(const Declaration* d) {
    if (d->first_decl_order) return d->first_decl_order;
    if (!d->ast_node) return 0;
    const Node& vd = *d->ast_node;
    if (d->kind == DeclKind::Variable && vd.kind == NodeKind::VarDecl
        && vd.children.size() >= 2 && vd.children[1]
        && vd.children[1]->kind == NodeKind::NameRef
        && vd.children[1]->tu_order > vd.tu_order) {
        return vd.children[1]->tu_order;
    }
    return vd.tu_order;
}

// Is `order` in the type of the member or the parameter `own`, ahead of its name? `S(decltype(r) r)` names the member `r`.
bool names_itself_in_its_type(const Node& own, std::uint32_t order) {
    return own.tu_order != 0 && own.children.size() >= 2 && own.children[1]
        && own.children[1]->kind == NodeKind::NameRef
        && own.tu_order < order && order < own.children[1]->tu_order;
}

// #2612 — the block-scope half of the same question: a block or
// function-scope declaration made AFTER the asking point
// ([basic.scope.pdecl]/1: its point of declaration follows its complete
// declarator) does not exist there yet, so it neither answers nor hides
// the name, and the walk goes on outward. `tu_order` is pre-order
// (ast.cpp `stamp_tu_order`), so a VarDecl numbers below its own
// initialiser — `int x = x;` still finds the new `x`. A class scope hides
// only the member whose own type asks (a complete-class context sees later
// members); not filtered is
// a namespace's own declaration (#682 / `lookup_visible_at` judge
// those), nor a declaration with no stamped position.
bool declared_in_block_after(const Scope* s, const Declaration* d,
                             std::uint32_t order) {
    if (!d->ast_node || d->is_compiler_builtin) return false;
    if (scope_pred::is_class(s)) {
        // The type of a member is written ahead of its name, where the
        // member is not declared yet: `decltype(a) a;` names an outer `a`.
        const Node& own = *d->ast_node;
        if (own.kind != NodeKind::VarDecl && own.kind != NodeKind::FieldDecl
            && own.kind != NodeKind::FuncDecl && own.kind != NodeKind::FuncDef) {
            return false;
        }
        return names_itself_in_its_type(own, order);
    }
    if (s->kind != ScopeKind::Block && s->kind != ScopeKind::Function) {
        return false;
    }
    // A parameter is never cut. `tu_order` is AST pre-order, and the
    // declarator keeps a TRAILING return type ahead of the parameter
    // list, so `auto f(const V& c) -> decltype(c.size())` numbers the
    // use of `c` BEFORE `c` itself; cutting there walked on to an outer
    // `c` (a namespace through a using-directive: std::size under
    // tests/unit/tree_interp/using_directive_transitive_nearest_enclosing).
    // Every use in the body comes after every parameter anyway; what is
    // given up is only `void f(decltype(b) a, int b)` (the historical
    // answer), except the parameter's own type, `S(decltype(r) r)`.
    if (d->ast_node->kind == NodeKind::ParamDecl) return names_itself_in_its_type(*d->ast_node, order);
    const std::uint32_t pos = point_of_declaration(d);
    return pos != 0 && pos > order;
}

bool visible_before(const Scope* s, const Declaration* d,
                                std::uint32_t tu, std::uint32_t order) {
    if (!order || !d) return true;
    if (d->owning_scope == s) return !declared_in_block_after(s, d, order);
    // find_direct may have folded an inline namespace's bucket. Read the
    // provenance from that actual bucket, just as the ordinary lookup does.
    const bool own_bucket = s->by_name.find(d->name) != s->by_name.end();
    for (const Scope* child : s->inline_namespace_children) {
        const auto* hit = child->find_direct(d->name);
        if (hit && (!own_bucket || d->owning_scope == child))
            return visible_before(child, d, tu, order);
    }
    return using_origin_visible(s, d, nullptr, tu, order);
}

void push_tu_directives(const Scope* t, std::uint32_t tu, std::uint32_t order,
                        std::vector<const Scope*>& work) {
    const std::size_t n = t->using_directives.size();
    const std::size_t stamped = t->using_directive_tus.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (tu != 0 && i < stamped && !t->using_directive_tus[i].has(tu)) {
            continue;
        }
        if (using_origin_visible(t, nullptr, t->using_directives[i], tu, order))
            work.push_back(t->using_directives[i]);
    }
}

void collect_using_nominees(const Scope* t, WalkScratch& scratch) {
    std::vector<const Scope*>& work = scratch.ud_work;
    work.clear();
    push_tu_directives(t, scratch.tu, scratch.declared_before_order, work);
    while (!work.empty()) {
        const Scope* n = work.back();
        work.pop_back();
        if (!n) continue;
        if (std::find(scratch.ud_seen.begin(), scratch.ud_seen.end(), n)
            != scratch.ud_seen.end()) {
            continue;
        }
        scratch.ud_seen.push_back(n);
        scratch.ud_pending.push_back(n);
        push_tu_directives(n, scratch.tu, scratch.declared_before_order, work);
    }
}

bool scope_encloses(const Scope* outer, const Scope* inner) {
    for (const Scope* p = inner; p; p = p->parent) {
        if (p == outer) return true;
    }
    return false;
}

void attach_using_nominees(const Scope* s, WalkScratch& scratch) {
    scratch.ud_here.clear();
    if (scratch.ud_pending.empty()) return;
    const bool root = !s->parent && !s->lambda_enclosing;
    if (!scope_pred::is_namespace_like(s) && !root) return;
    auto keep = scratch.ud_pending.begin();
    for (const Scope* n : scratch.ud_pending) {
        if (root || scope_encloses(s, n)) {
            scratch.ud_here.push_back(n);
        } else {
            *keep++ = n;
        }
    }
    scratch.ud_pending.erase(keep, scratch.ud_pending.end());
}

// [basic.scope.pdecl] on the same edge. A block scope's `by_name` holds
// everything the block EVER declares, with no position in it, so the
// hoisted closure would otherwise see a declaration written AFTER the
// lambda — and that is not a miss but a silently WRONG answer: in
// tests/unit/tree_interp/lambda_local_type_alias.in case 18 the body
// means the enclosing `::OrderClock` (7) and a later
// `using OrderClock = ns::SC;` in the same block would hijack it (3).
// The whole crossed chain is the blocks the lambda is lexically inside,
// so a plain line/column comparison against the lambda's own start is
// the position test — the same rule `BlockFrame::upto` enforces on the
// alias-copying side (#861).
bool declared_after(const Declaration* d, const SourceLocation& at) {
    if (!d) return false;
    if (d->location.line != at.line) return d->location.line > at.line;
    return d->location.column > at.column;
}

const std::vector<Declaration*>* walk_chain(const Scope* from,
                                            std::string_view name,
                                            bool& ambiguous_out,
                                            WalkScratch& scratch,
                                            std::uint32_t tu) {
    // #1397 — the `lambda_enclosing` edge and its three rules (template
    // stop, capture filter, declared-after) are ONE object shared with
    // every other by-name walker that crosses it (lookup.h
    // `LambdaEdgeWalk`). A declaration made inside a TEMPLATE means
    // something different in every instance, and a hoisted closure is
    // ONE class living outside the template, never re-substituted — so
    // without the stop tests/unit/tree_interp/lambda_alias_tparam_target
    // _not_rebound.in pinned the PRIMARY's `using Clock = T;` and
    // answered the global `::T` (99) instead of the template argument.
    LambdaEdgeWalk edge(scratch.lambda_template_stop,
                        !scratch.unevaluated_operand);
    scratch.ud_pending.clear();
    scratch.ud_seen.clear();
    scratch.tu = tu;
    for (const Scope* s = from; s != nullptr; s = edge.next(s)) {
        const auto* direct = s->find_direct(name);
        if (edge.skips(s)) continue;
        // The members of an inline or an unnamed namespace are found beside the
        // enclosing namespace's own ([namespace.def]/8, [namespace.unnamed]/1); not those of
        // an unnamed one for `::f` ([namespace.qual]/3).
        if (direct && !s->inline_namespace_children.empty()
            && scope_pred::is_namespace_like(s)) {
            scratch.inline_members.clear();
            append_named_inline_members(s, name, scratch.inline_members, tu,
                                        /*unnamed_too=*/!scratch.global_qualified);
            // Only functions overload; a member declared after the use is
            // not there yet.
            auto& all = scratch.inline_members;
            const std::uint32_t order = scratch.declared_before_order;
            all.erase(std::remove_if(all.begin(), all.end(), [&](const Declaration* d) {
                return d->owning_scope != s && order && point_of_declaration(d) > order;
            }), all.end());
            if (all.size() > direct->size()
                && std::all_of(all.begin(), all.end(), [](const Declaration* d) {
                       return d->kind == DeclKind::Function;
                   }))
                direct = &all;
        }
        // A dependent using-declaration may have had no primary member
        // to register. Its concrete denoted set is still an own member set.
        if (!direct && scratch.definition_st && scope_pred::is_class(s)
            && s->owning_decl) {
            scratch.using_members.clear();
            if (using_declared_member_set(s->owning_decl, name, scratch.using_members)
                    == UsingSet::Resolved && !scratch.using_members.empty())
                direct = &scratch.using_members;
        }
        // #1716 — collect this scope's directives, then attach every
        // pending nominee whose nearest enclosing namespace is `s`.
        if (!s->using_directives.empty()) collect_using_nominees(s, scratch);
        attach_using_nominees(s, scratch);
        const bool cap_filter = edge.filters(s);
        if (cap_filter && direct) {
            bool any_hidden = false;
            for (Declaration* d : *direct) {
                if (edge.hides(s, d)) {
                    any_hidden = true;
                    break;
                }
            }
            if (any_hidden) {
                scratch.nocap.clear();
                for (Declaration* d : *direct) {
                    if (!edge.hides(s, d)) scratch.nocap.push_back(d);
                }
                // `int x; [] { return x; }` means that `x`, which has no value in the closure, and no
                // other one further out ([basic.lookup.unqual]/1).
                if (scratch.nocap.empty() && !scratch.qualifiers_only
                    && std::any_of(direct->begin(), direct->end(), [&](const Declaration* d) {
                           return d && d->owning_scope == s && !d->is_extern_decl && edge.waits_for_capture(d); }))
                    return nullptr;
                direct = scratch.nocap.empty() ? nullptr
                                               : &scratch.nocap;
            }
        }
        // Strip invisible dtor entries from the direct hit; a bucket
        // holding ONLY the dtor must not stop the outward walk (the
        // injected-class-name / enclosing-scope declaration is what
        // the name means there).
        // #798 strips another-TU's TU-local entries in the same pass,
        // and for the same reason: a bucket left EMPTY by the strip must
        // not stop the walk — TU 5 looking up `helper` must fall through
        // TU 3's unnamed-namespace `helper` to whatever the name means
        // further out, exactly as if TU 3's had never been declared.
        //
        // c3 (#657 residue) — the class's OWN constructors, when the
        // lookup STARTS in the class scope (`s == from`: the
        // base-clause, a data member's or a member declaration's type,
        // an NSDMI). [class.ctor.general]/1: a constructor has no name
        // and is never found by name lookup; the class's name there
        // is the injected-class-name ([class.pre]/2). From a NESTED
        // scope the injected-class-name rule below already puts the
        // class next to them, but it is gated off at `s == from` (the
        // specialization-declarator slot must reach the PRIMARY one
        // scope out), so a class that declares ANY constructor
        // answered its own name with that constructor alone: the
        // single-candidate rule pinned it, `struct value_type :
        // view_iface<value_type> { value_type(V); }` filed
        // `view_iface<ctor>` — a key no speller can qualify (the
        // #657 prefix reads a ClassDecl) and a `D&` no lowering can
        // type. Stripped, the walk continues outward exactly as for a
        // class WITHOUT constructors, and finds the class's own
        // declaration (or, for a specialization, the primary) one
        // scope further out.
        //
        // #1727 — the same rule from a NESTED scope (a member body, a
        // nested class, a lambda in a member): an unqualified use of
        // the class's own name reaches the class scope and finds the
        // constructors there next to the injected-class-name the arm
        // below adds — {ctor…, class}, a tie no `sizeof` operand or
        // template argument breaks. A constructor is never found by
        // name ([class.ctor.general]/1); only the QUALIFIED `X::X`
        // names it ([class.qual]/2), and that goes through the
        // component loop's `find_direct`, not here.
        // #1900 — nor is a constructor of `B` that `using B::B;` files in this class.
        const bool strip_ctors = scope_pred::is_class(s);
        if (direct) {
            bool any_dtor = false;
            for (Declaration* d : *direct) {
                if (is_invisible_dtor_entry(d)
                    || (strip_ctors
                        && is_inherited_invisible_ctor_entry(d))) {
                    any_dtor = true;
                    break;
                }
            }
            const bool any_foreign = has_foreign_tu_local(*direct, tu);
            bool late_import = false;
            if (scratch.declared_before_order) {
                for (Declaration* d : *direct)
                    if (!visible_before(s, d, tu, scratch.declared_before_order))
                        late_import = true;
            }
            if (any_dtor || any_foreign || late_import) {
                scratch.nodtor.clear();
                for (Declaration* d : *direct) {
                    if (!is_invisible_dtor_entry(d)
                        && !(strip_ctors
                             && is_inherited_invisible_ctor_entry(d))
                        && visible_in_tu(d, tu)
                        && visible_before(s, d, tu, scratch.declared_before_order)) {
                        scratch.nodtor.push_back(d);
                    }
                }
                // #1498 — the strip erased the WHOLE bucket, and
                // "as if it had never been declared" includes what
                // `find_direct` would then have folded in: an inline /
                // unnamed-namespace child's entry for the same name,
                // which its own-bucket-first shortcut skipped while the
                // (foreign) enclosing entry existed. Under `--program`
                // the global scope and the unnamed-namespace body scope
                // are BOTH shared, so TU 1's file-scope
                // `namespace fs = std::filesystem;` sat in the global
                // bucket and hid TU 2's unnamed-namespace alias of the
                // same name from every TU-2 use site whose scope chain
                // reaches global (an out-of-line member definition), and
                // `fs::directory_iterator(…)` stopped naming a type.
                if (scratch.nodtor.empty()) {
                    if (const auto* inl =
                            s->find_direct_inline_children(name)) {
                        for (Declaration* d : *inl) {
                            if (!is_invisible_dtor_entry(d)
                                && visible_in_tu(d, tu)
                                && visible_before(s, d, tu, scratch.declared_before_order)) {
                                scratch.nodtor.push_back(d);
                            }
                        }
                    }
                }
                direct = scratch.nodtor.empty() ? nullptr
                                                : &scratch.nodtor;
            }
        }
        if (scratch.qualifiers_only && direct) {
            scratch.qualifiers.clear();
            for (Declaration* d : *direct)
                if (qualifier_declaration(d)) scratch.qualifiers.push_back(d);
            if (scratch.qualifiers.empty()) {
                if (const auto* inl = s->find_direct_inline_children(name))
                    for (Declaration* d : *inl)
                        if (qualifier_declaration(d) && visible_in_tu(d, tu)
                            && visible_before(s, d, tu, scratch.declared_before_order))
                            scratch.qualifiers.push_back(d);
            }
            direct = scratch.qualifiers.empty() ? nullptr : &scratch.qualifiers;
        }
        const bool has_using = !scratch.ud_here.empty();
        const bool has_bases = (scope_pred::is_class(s)
                                 && s->owning_decl
                                 && !s->owning_decl->bases.empty());
        // [class.pre]/3 — the injected-class-name: inside a class
        // body the class's own name also denotes the class type.
        // Fires only when (a) ordinary lookup found nothing in
        // inner scopes for the class's own name AND (b) the lookup
        // originates from a strictly nested scope (`s != from`).
        // Condition (b) keeps the class's own declarator name slot
        // (the TemplateId of an explicit / partial specialization)
        // out of the injection — `scope_for(spec.ClassDecl)` binds
        // the spec's class scope to the wrapping ClassDecl, so a
        // NameRef child looks up Box from the class scope even
        // though lexically it precedes the body; existing
        // instantiation dump passes rely on that NameRef resolving
        // to the PRIMARY template. CB-58 follow-on.
        // The injected-class-name is a TYPE. It must surface even when
        // the class scope already has direct entries for the same name
        // — namely the constructors, which register as `Function`
        // declarations under the class's own name. With ≥2 ctors a
        // type-position use of the class name inside the body (e.g. a
        // ctor parameter typed `W` / `const W&`) otherwise saw only the
        // ctor overload set and no Type to bind to (resolved fine for a
        // global class only because unqualified lookup later fell
        // through to the enclosing scope). Inject whenever no Type-kind
        // declaration for the name is already present in `direct`. CB-171.
        bool direct_has_type = false;
        if (direct) {
            for (const Declaration* d : *direct) {
                if (d && d->kind == DeclKind::Type) { direct_has_type = true; break; }
            }
        }
        const bool inject_candidate =
            !direct_has_type
            && s != from
            && scope_pred::is_class(s)
            && s->owning_decl
            && s->owning_decl->name == name;
        if (!has_using && !has_bases && !inject_candidate) {
            if (direct) return direct;
            continue;
        }
        // Union: collect direct + each using-directive's direct +
        // inherited names from class bases (transitively).
        scratch.uni.clear();
        // c3-r3 / w2-r2 / w10 — the class's own entries as the set the
        // ONE producer builds (append_class_own_entries): own
        // declarations ahead of using-introduced functions
        // ([namespace.udecl]/15), each entry as the entity it denotes,
        // a class-template base's using-declared functions as the base
        // instance's overload set after them.
        if (direct) {
            append_class_own_entries(s, s->owning_decl, *direct,
                                     scratch.uni);
        }
        if (inject_candidate) {
            Declaration* cls = const_cast<Declaration*>(s->owning_decl);
            bool dup = false;
            for (Declaration* e : scratch.uni) {
                if (e == cls) { dup = true; break; }
            }
            if (!dup) scratch.uni.push_back(cls);
        }
        for (const Scope* ud : scratch.ud_here) {
            const auto* udh = ud->find_direct(name);
            if (!udh) continue;
            // Every inline namespace of the nominated one adds its functions (`operator""s` of
            // `std::literals` is in `string_literals` and in `chrono_literals`).
            std::vector<Declaration*> with_inline;
            if (!ud->inline_namespace_children.empty()) {
                append_named_inline_members(ud, name, with_inline, tu);
                if (with_inline.size() > udh->size()
                    && std::all_of(with_inline.begin(), with_inline.end(), [](const Declaration* d) {
                           return d->kind == DeclKind::Function;
                       }))
                    udh = &with_inline;
            }
            for (Declaration* d : *udh) {
                if (!visible_before(ud, d, tu, scratch.declared_before_order)
                    || (scratch.qualifiers_only && !qualifier_declaration(d))) continue;
                bool dup = false;
                for (Declaration* e : scratch.uni) {
                    if (e == d) { dup = true; break; }
                }
                if (!dup) scratch.uni.push_back(d);
            }
        }
        // #1757 / #1728 — [class.member.lookup]/4-5: the lookup set of
        // a class for a name is the class's OWN declarations whenever
        // it has any; the bases are merged ONLY when it has none. That
        // is the rule the qualified step of `lookup()` (`D::x`) already
        // applies (bases only on a `find_direct` miss); this arm used
        // to union the bases in regardless, so a derived data member
        // `x` used inside a member body answered {D::x, B::x} — two
        // candidates, a Placeholder — while a derived member FUNCTION
        // survived only because overload_candidates.cpp's same-signature dedup
        // keeps the first. The class's own name is always one of its
        // own declarations too — the injected-class-name
        // ([class.pre]/2) — even at `s == from`, where it is not put
        // into the set (see `inject_candidate`) and the walk reaches
        // the same entity one scope further out: the bases must not be
        // consulted for it either, or a base's member alias of that
        // name (`TB<int>::Holder` in `struct Holder : TB<int>`) beats
        // the class itself.
        const bool own_scope_declares =
            !scratch.uni.empty()
            || (scope_pred::is_class(s) && s->owning_decl
                && s->owning_decl->name == name);
        if (has_bases && !own_scope_declares) {
            std::unordered_set<const Declaration*> seen;
            bool base_ambiguous = false;
            collect_from_bases(s->owning_decl, name, scratch.uni,
                                seen, base_ambiguous, nullptr, scratch.qualifiers_only,
                                scratch.definition_st, &scratch.excluded_dependent_base,
                                scratch.inspect_primary_members);
            if (base_ambiguous) ambiguous_out = true;
        }
        // Same invisibility rule for the union path — a base class's
        // dtor entry (collect_from_bases) must not surface either, and
        // neither may another TU's TU-local name arriving through a
        // using-directive (#798).
        // #1397 adds the third strip: past a `lambda_enclosing` edge a
        // name that would need a capture is not reachable either.
        scratch.uni.erase(
            std::remove_if(scratch.uni.begin(), scratch.uni.end(),
                           [tu, cap_filter, &edge, s](Declaration* d) {
                               return is_invisible_dtor_entry(d)
                                      || !visible_in_tu(d, tu)
                                      || (cap_filter && edge.hides(s, d));
                           }),
            scratch.uni.end());
        if (!scratch.uni.empty()) return &scratch.uni;
    }
    return nullptr;
}

}  // namespace

// The type `written` names, through aliases and alias templates with arguments
// (`bool_constant<true>` is `integral_constant<bool, true>`). `keep` owns what the
// expansion of an alias template makes.
const Node* written_class(const Node& written, NodePtr& keep) {
    const Node* named = peel_base_spec_alias(written);
    for (int depth = 0; named && depth < 16; ++depth) {
        if (named->kind != NodeKind::TemplateId || named->children.empty() || !named->children[0]) break;
        const Node& head = *named->children[0];
        const Declaration* alias = head.resolved_decl;
        if (!alias && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            alias = head.children.back()->resolved_decl;
        if (!alias || !alias->ast_node || alias->ast_node->kind != NodeKind::UsingAliasDecl) break;
        NodePtr next = expand_alias_template_pattern(*named, *alias);
        if (!next) break;
        keep = std::move(next);
        named = peel_base_spec_alias(*keep);
    }
    return named;
}

// What the name of the variable captured by `d` (a member of a closure, or a
// Capture) denotes around the lambda: the variable, or an enclosing lambda's
// own capture of it. Null for any other declaration: an init-capture has its
// initializer and is a variable of its own.
static const Declaration* captured_from(SymbolTable& st, const Declaration& d, std::uint32_t tu_order) {
    const Scope* in = d.owning_scope;
    const Node* node = d.ast_node;
    if (d.kind != DeclKind::Variable || !in || !node) return nullptr;
    const Scope* around = nullptr;
    if (in->kind == ScopeKind::Class && node->kind == NodeKind::VarDecl && node->children.size() == 2
        && node->captured_as != Node::CapturedAs::Own)
        around = in->lambda_enclosing;
    else if (node->kind == NodeKind::Capture && node->children.size() == 1)
        around = in->parent;
    if (!around) return nullptr;
    LookupRequest req;
    req.path = {d.name};
    req.from_scope = const_cast<Scope*>(around);
    req.kind = LookupKind::Ordinary;
    const LookupResult res = lookup_visible_at(st, req, tu_order);
    return res.is_ambiguous || res.candidates.size() != 1 ? nullptr : res.candidates.front();
}

// `const auto v = 2;`, `const E v = e;`: whether the type is integral is known
// later. Where a constant is required, naming the copy in the closure is right
// for none of these.
bool const_with_initializer(const Declaration& d) {
    return d.ast_node && const_with_initializer(*d.ast_node);
}
bool const_with_initializer(const Node& var) {
    const Node* const v = &var;
    if (v->kind != NodeKind::VarDecl || v->children.size() < 3 || !v->children[0] || !v->children[2]) return false;
    bool is_const = false;
    for (const Node* t = v->children[0].get(); t && t->kind == NodeKind::QualifiedType;
         t = t->children.empty() ? nullptr : t->children[0].get()) {
        if (t->keyword_id == KeywordId::Volatile) return false;
        is_const = is_const || t->keyword_id == KeywordId::Const;
    }
    return is_const;
}

const Declaration* constant_behind_capture(SymbolTable& st, const Declaration& member,
                                           std::uint32_t tu_order) {
    const Declaration* d = &member;
    for (int nested = 0; nested < 16; ++nested) {
        d = captured_from(st, *d, tu_order);
        if (!d) return nullptr;
        if (d->kind == DeclKind::Variable && (!crossing_needs_capture(d) || const_with_initializer(*d))) {
            // In a template it may have a value for an instance only: the
            // closure of the instance asks again there. With one value for all
            // of them it is read here; the instances may share this closure.
            for (const Scope* s = d->owning_scope; s; s = s->parent)
                if (s->kind == ScopeKind::TemplateParams)
                    return across_instances(st, *d, /*depth=*/1) == AcrossInstances::Same ? d : nullptr;
            return d;
        }
    }
    return nullptr;
}

static AcrossInstances across_instances(SymbolTable& st, const Node& n, Scope* scope, int depth);

// Is `s` written inside a template: the body of a closure is where the lambda is.
static bool written_in_template(const Scope* s) {
    for (; s; s = s->parent) {
        if (scope_inside_template(s)) return true;
        while (s->lambda_enclosing) {
            s = s->lambda_enclosing;
            if (scope_inside_template(s)) return true;
        }
    }
    return false;
}

bool constant_of_template(const Declaration& d) {
    return d.kind == DeclKind::Variable && !d.is_static_local && !crossing_needs_capture(&d)
        && written_in_template(d.owning_scope);
}

AcrossInstances across_instances(SymbolTable& st, const Declaration& d, int depth) {
    if (d.kind == DeclKind::TemplateParam) return AcrossInstances::Differs;
    if (!d.owning_scope || !d.ast_node || depth > 8) return AcrossInstances::Unknown;
    if (!written_in_template(d.owning_scope)) return AcrossInstances::Same;
    const Node& def = *d.ast_node;
    // The body of a lambda finds a capture as a Capture or as the member of the
    // closure, according to the copy of the body.
    if (def.kind == NodeKind::Capture || (d.owning_scope->kind == ScopeKind::Class && d.owning_scope->lambda_enclosing)) {
        const Declaration* outer = captured_from(st, d, def.tu_order);
        return outer ? across_instances(st, *outer, depth) : AcrossInstances::Unknown;
    }
    const bool alias = def.kind == NodeKind::UsingAliasDecl;
    if (!alias && def.kind != NodeKind::VarDecl && def.kind != NodeKind::ParamDecl) return AcrossInstances::Unknown;
    AcrossInstances all = AcrossInstances::Same;
    // The initializer says something about the type of `d` where that is
    // deduced; the value of another name stands in the type (`int v[n]`).
    const Node* type = def.children.empty() ? nullptr : def.children[0].get();
    const bool deduced = !type || type_has_auto_placeholder(*type)
        || (type->kind == NodeKind::ArrayType && type->children.size() < 2);
    const std::size_t end = alias || depth > 0 || deduced ? def.children.size() : 1;
    for (std::size_t i = 0; i < end; ++i)
        if (def.children[i] && i != (alias ? 0u : 1u))   // the name
            all = std::max(all, across_instances(st, *def.children[i], d.owning_scope, depth + 1));
    return all;
}

static AcrossInstances across_instances(SymbolTable& st, const Node& n, Scope* scope, int depth) {
    if (n.kind == NodeKind::LambdaExpr) return AcrossInstances::Unknown;
    AcrossInstances all = AcrossInstances::Same;
    if (n.kind == NodeKind::NameRef && !is_global_qualified_name(n)) {
        LookupRequest req;
        req.path = {n.text};
        req.from_scope = scope;
        req.kind = LookupKind::Ordinary;
        req.tu = n.tu_index;
        req.lambda_template_stop = false;
        const LookupResult res = lookup_visible_at(st, req, n.tu_order);
        if (res.is_ambiguous || res.candidates.empty()) return AcrossInstances::Unknown;
        for (const Declaration* d : res.candidates) all = std::max(all, across_instances(st, *d, depth));
        return all;
    }
    // Of a path, the first name is looked up here.
    const bool path = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < n.children.size() && !(path && i > 0); ++i)
        if (n.children[i]) all = std::max(all, across_instances(st, *n.children[i], scope, depth));
    return all;
}

const Declaration* entity_behind_capture(SymbolTable& st, const Declaration& member,
                                         std::uint32_t tu_order) {
    const Declaration* d = &member;
    for (int nested = 0; nested < 16; ++nested) {
        const Declaration* outer = captured_from(st, *d, tu_order);
        if (!outer) {
            // Nothing further out is right only for the variable itself.
            const NodeKind k = d->ast_node ? d->ast_node->kind : NodeKind::Capture;
            return k == NodeKind::ParamDecl || k == NodeKind::StructuredBindingDecl
                    || (k == NodeKind::VarDecl && d->owning_scope
                        && d->owning_scope->kind != ScopeKind::Class)
                ? d : nullptr;
        }
        d = outer;
    }
    return nullptr;
}

const Declaration* init_capture_behind(SymbolTable& st, const Declaration& member, std::uint32_t tu_order) {
    const Declaration* d = &member;
    for (int nested = 0; nested < 16; ++nested) {
        const Declaration* outer = captured_from(st, *d, tu_order);
        if (!outer) break;
        d = outer;
    }
    const Node* const n = d->ast_node;
    if (!n || !d->owning_scope) return nullptr;
    const bool in_closure = n->kind == NodeKind::VarDecl && d->owning_scope->kind == ScopeKind::Class
        && d->owning_scope->lambda_enclosing;
    const bool init = n->kind == NodeKind::Capture ? n->children.size() > 1
        : in_closure && (n->children.size() > 2 || n->captured_as == Node::CapturedAs::Own);
    return init ? d : nullptr;
}

const Declaration* class_template_instance_decl(const Node& written,
                                                const Declaration* primary) {
    const Scope* scope = written_template_id_instance_scope(written, primary);
    return scope ? scope->owning_decl : nullptr;
}


// w10 — the public face of `append_class_own_entries` (lookup.h).
void class_own_member_set(const Scope* class_scope, std::string_view name,
                          std::vector<Declaration*>& out) {
    if (!class_scope) return;
    const auto* direct = class_scope->find_direct(name);
    if (!direct || direct->empty()) return;
    append_class_own_entries(class_scope, class_scope->owning_decl,
                             *direct, out);
}

// #2133 — lookup.h.
bool class_using_set_undecided(const Scope* class_scope,
                               std::string_view name) {
    if (!scope_pred::is_class(class_scope)
        || scope_pred::is_template_params(class_scope->parent)) {
        return false;
    }
    const Declaration* owner = class_scope->owning_decl;
    const auto* direct = class_scope->find_direct(name);
    if (!owner || !direct) return false;
    for (Declaration* d : *direct) {
        if (!is_using_primary_function_entry(class_scope, owner, d)) continue;
        std::vector<Declaration*> mapped;
        std::unordered_set<const Declaration*> mseen;
        if (!map_using_primary_member_to_instance(owner, d, mapped, mseen)) {
            return true;
        }
    }
    return false;
}

// #1397 — the crossing rule of the `lambda_enclosing` edge (lookup.h).
// The three filters are the file-local predicates above
// (`crossing_needs_capture`, `capture_filtered`, `declared_after`) and
// C-2's `scope_inside_template`; this object is the only thing that
// combines them, for `walk_chain` and for lower_type.cpp's class walk.
const Scope* LambdaEdgeWalk::next(const Scope* s) {
    if (s->lambda_enclosing) {
        crossed_ = true;
        // The closure class scope's node is the synthesized ClassDecl,
        // stamped with the LambdaExpr's own start (the primary closure
        // in lower_lambdas, the per-instance one in instantiate_closures.cpp
        // `synthesize_for_lambda`).
        if (s->ast_node) at_ = s->ast_node->start_loc;
        return s->lambda_enclosing;
    }
    return s->parent;
}

bool LambdaEdgeWalk::skips(const Scope* s) const {
    return crossed_ && template_stop_ && scope_inside_template(s);
}

bool LambdaEdgeWalk::filters(const Scope* s) const {
    return crossed_ && capture_filtered(s);
}

bool LambdaEdgeWalk::hides(const Scope* s, const Declaration* d) const {
    if (!filters(s)) return false;
    return (capture_filter_ && crossing_needs_capture(d))
        || declared_after(d, at_);
}

bool LambdaEdgeWalk::waits_for_capture(const Declaration* d) const {
    return capture_filter_ && crossing_needs_capture(d) && !declared_after(d, at_);
}

bool LambdaEdgeWalk::pin_declared_after(const Scope* from,
                                        const Declaration* d) {
    if (!d || !d->owning_scope) return false;
    for (const Scope* s = from; s != nullptr; s = next(s)) {
        if (s != d->owning_scope) continue;
        return filters(s) && declared_after(d, at_);
    }
    return false;
}

const Declaration* uninstantiated_base_member(SymbolTable& st, const Declaration* cls,
                                              std::string_view name, bool* unknown, bool unqualified) {
    bool none = false;
    return member_lookup::uninstantiated_base_member(st, cls, name, 0, unknown ? *unknown : none, nullptr, false,
                                                     unqualified);
}

Scope* own_or_base_scope(const Declaration* cls, const Declaration* named) {
    return member_lookup::own_or_base_scope(cls, named, 0);
}

bool has_base_written(const Declaration* cls, std::string_view name) {
    auto names_it = [&](const Node* spec) {
        if (spec && spec->kind == NodeKind::PackExpansion && !spec->children.empty())
            spec = spec->children[0].get();
        const Node* base = spec && spec->kind == NodeKind::BaseSpec && !spec->children.empty()
            ? spec->children[0].get() : nullptr;
        return base && base->kind == NodeKind::NameRef && base->text == name;
    };
    if (!cls || !cls->ast_node) return false;
    for (const auto& c : cls->ast_node->children) {
        if (names_it(c.get())) return true;
        if (!c || c->kind != NodeKind::BaseSpecList) continue;
        for (const auto& spec : c->children)
            if (names_it(spec.get())) return true;
    }
    return false;
}

bool using_declaration_hides(const Scope* from, const Declaration& found,
                             std::string_view name) {
    for (const Scope* s = from; s && s != found.owning_scope;
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
        if (s->kind == ScopeKind::Class && s->owning_decl
            && using_declaration_of_value(*s->owning_decl, name)) return true;
    return false;
}

bool uninstantiated_base_may_hide(SymbolTable& st, const Scope* from,
                                  const Declaration& found, std::string_view name) {
    // The members a type or a function template of a base has are read elsewhere;
    // those names keep their declaration unless a value is proved to hide it.
    const bool any = found.kind == DeclKind::Variable || found.kind == DeclKind::Enumerator;
    for (const Scope* s = from; s && s != found.owning_scope;
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->kind != ScopeKind::Class || !s->owning_decl) continue;
        if (s->owning_decl->name == name) return false;   // the injected-class-name
        bool unknown = false;
        const Declaration* d =
            member_lookup::uninstantiated_base_member(st, s->owning_decl, name, 0, unknown);
        // Found under the name of the base itself, a constructor stands for its
        // injected-class-name.
        const bool type = d && (d->kind == DeclKind::Type
                                || (d->owning_scope && d->owning_scope->owning_decl
                                    && d->owning_scope->owning_decl->name == name));
        if (any ? d || unknown : d && !type) return true;
    }
    return false;
}

namespace {
// Does the function declare a member of a specialization, `C<int>::f`?
bool is_member_of_template_id(const Node* fn) {
    if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::CtorDef
                && fn->kind != NodeKind::OutOfLineDtorDef)) return false;
    const std::size_t at = fn->kind == NodeKind::FuncDef ? 1 : 0;
    const Node* const name = at < fn->children.size() ? fn->children[at].get() : nullptr;
    const auto is_id = [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; };
    return name && (name->kind == NodeKind::TemplateId
                    || (name->kind == NodeKind::QualifiedName
                        && std::any_of(name->children.begin(), name->children.end(), is_id)));
}
}  // namespace

bool member_of_instance_may_hide(const Scope* from, const Declaration* found) {
    if (found && found->kind == DeclKind::Namespace) return false;
    bool in_block = false, inside = false;
    for (const Scope* s = from; s && !(found && s == found->owning_scope);
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        in_block = in_block || s->kind == ScopeKind::Block;
        inside = inside || (in_block && s->kind == ScopeKind::Function && is_member_of_template_id(s->ast_node));
        const Declaration* const cls = s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
        if (!inside || !cls) continue;
        if (cls->has_specialization) return true;
        if (cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl)
            for (const auto& c : cls->ast_node->children)
                if (c && c->kind != NodeKind::ClassBody && member_lookup::names_template_param(*c, cls->introduced_scope))
                    return true;
    }
    return false;
}

void pin_type_names(SymbolTable& st, Node& n, const Scope* at) {
    const bool qualified = n.kind == NodeKind::QualifiedName;
    if ((qualified || n.kind == NodeKind::NameRef) && !n.resolved_decl && !n.is_dependent) {
        LookupRequest req;
        if (!qualified) req.path = {n.text};
        for (const auto& c : n.children) {
            if (!qualified) break;
            if (c && c->kind == NodeKind::TemplateId)   // `Wrap<long>::type`
                for (const auto& part : c->children)
                    if (part && (c == n.children.front() || part->kind == NodeKind::TemplateArgList)) pin_type_names(st, *part, at);
            if (!c || c->kind != NodeKind::NameRef || c->is_dependent) return;
            req.path.push_back(c->text);
        }
        req.from_scope = const_cast<Scope*>(at);
        apply_global_qualifier(st, n, req);
        const LookupResult res = lookup(st, req);
        if (!res.is_ambiguous && res.candidates.size() == 1 && !res.candidates[0]->is_dependent
            && (res.candidates[0]->kind == DeclKind::Type || res.candidates[0]->kind == DeclKind::TypeAlias))
            n.resolved_decl = const_cast<Declaration*>(res.candidates[0]);
    }
    if (qualified) return;
    for (auto& c : n.children)
        if (c) pin_type_names(st, *c, at);
}

NodePtr type_in_instance(const Node& type, const Node& derived, const Declaration& of,
                         const target::TargetInfo& ti, bool in_body) {
    const Node* id = &derived;
    if (id->kind == NodeKind::QualifiedName && !id->children.empty())
        id = id->children.back().get();
    const Node* decl = of.template_decl_node;
    if (id->kind != NodeKind::TemplateId || id->children.size() < 2 || !decl
        || decl->children.empty() || decl->children[0]->kind != NodeKind::TemplateParamList)
        return nullptr;
    const auto& params = decl->children[0]->children;
    const auto& args = id->children[1]->children;
    if (params.size() != args.size()) return nullptr;
    SubstitutionMap mapping;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* name = params[i]
            ? ast_helpers::template_param_name_node(*params[i]) : nullptr;
        if (!name || params[i]->is_pack || !args[i]
            || args[i]->kind == NodeKind::PackExpansion) return nullptr;
        mapping[name->text] = args[i].get();
    }
    // Before `mark_dependent_names` no name of the template carries the mark.
    NodePtr pattern = deep_copy(type);
    auto mark = [&](auto&& self, Node& n) -> void {
        if (n.kind == NodeKind::NameRef && mapping.count(n.text)) n.is_dependent = true;
        for (auto& c : n.children)
            if (c) self(self, *c);
    };
    mark(mark, *pattern);
    InjectedClassNameMap injected;
    if (in_body) {
        injected.name = of.name;
        injected.decls[&of] = injected.synth_template_id = &derived;
        if (pattern->kind == NodeKind::NameRef && pattern->text == of.name) pattern->resolved_decl = const_cast<Declaration*>(&of);
    }
    SubstitutionResult r = substitute(*pattern, mapping, {}, injected, ti);
    return r.ok ? std::move(r.tree) : nullptr;
}

namespace {

// Do the arguments of the template-id `type` choose no specialization of `of`?
bool is_instance_of_primary(SymbolTable& st, const Node& type, const Declaration& of) {
    const Node* id = type.kind == NodeKind::QualifiedName && !type.children.empty()
        ? type.children.back().get() : &type;
    if (id->kind != NodeKind::TemplateId || id->children.size() < 2) return false;
    std::vector<const Node*> args;
    for (const auto& a : id->children[1]->children) args.push_back(a.get());
    const SpecMatch pick = select_specialization(st, of, args);
    return !pick.spec && !pick.undecided && !pick.ambiguous && !pick.constraint_undecided;
}

// See `uninstantiated_base_with_type`. `unqualified`: a base that depended on the parameters of the template that `cls`
// is an instance of is not searched ([temp.dep]/3) unless `of_one_class`, in a member that is specialized for `cls`; the
// name of a variable template is taken too. `unknown`: a base is a type that has no name yet.
NodePtr base_with_type(SymbolTable& st, const Declaration* cls, std::string_view name, const Node* instance,
                       bool or_alias, bool unqualified, bool& unknown, bool of_one_class = false) {
    if (instance && !is_instance_of_primary(st, *instance, *cls)) return nullptr;
    std::vector<BaseStep> path;
    const Declaration* d =
        member_lookup::uninstantiated_base_member(st, cls, name, instance ? 1 : 0, unknown,
                                                  &path, false, unqualified && !of_one_class);
    if (!d || (d->kind != DeclKind::Type && !(or_alias && d->kind == DeclKind::TypeAlias)
               && !(unqualified && d->kind == DeclKind::Variable && d->template_decl_node)))
        return nullptr;
    NodePtr base;
    for (std::size_t i = path.size(); i-- > 0;) {
        const BaseStep& step = path[i];
        if (!step.type) return nullptr;
        const bool outermost = i + 1 == path.size();
        const Declaration* of = outermost ? (instance ? cls : nullptr) : path[i + 1].tmpl;
        NodePtr written = deep_copy(*step.type);
        pin_type_names(st, *written, step.at);
        base = of ? type_in_instance(*written, outermost ? *instance : *base, *of,
                                     st.target_info())
                  : std::move(written);
        if (!base || (step.undecided && !is_instance_of_primary(st, *base, *step.tmpl)))
            return nullptr;
    }
    return base;
}

// May a name in a class stand for `d`, a member of a base that ordinary lookup does not see yet, as a path through that base?
// Not a part of an object or a function: `&m` is no `&Base<int>::m`, and a virtual function is called by its name.
// `in_lambda`: what needs an object is no member of the object that the lambda is.
bool is_named_by_path(const Declaration& d, bool in_lambda) {
    return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias || d.kind == DeclKind::Enumerator
        || ((d.kind == DeclKind::Variable || d.kind == DeclKind::Function) && d.is_static_member)
        || (d.template_decl_node && (d.kind == DeclKind::Variable || (d.kind == DeclKind::Function && !in_lambda)));
}

// What `Wrap<long>::type` is in the template `Wrap`: the class `struct type {...}` (`cls`), or `Base<long>` for
// `using type = Base<T>;`, whose names need not be bound yet.
NodePtr member_type_of_template(SymbolTable& st, const Node& type, const Declaration*& cls) {
    const std::size_t parts = type.kind == NodeKind::QualifiedName ? type.children.size() : 0;
    const Node* const around = parts > 1 ? type.children[parts - 2].get() : nullptr;
    if (!around || around->kind != NodeKind::TemplateId || around->children.size() < 2 || type.children[parts - 1]->kind != NodeKind::NameRef)
        return nullptr;
    const Declaration* const primary = class_template_primary(*around->children[0]);
    if (!primary || !is_instance_of_primary(st, *around, *primary)) return nullptr;
    const Scope* const members = scope_pred::class_body_of_template_params(primary->introduced_scope);
    const auto* const found = members ? members->find_direct(type.children[parts - 1]->text) : nullptr;
    if (!found || found->size() != 1 || found->front()->template_decl_node || !found->front()->ast_node) return nullptr;
    const Node* const target = ast_helpers::alias_target_of(*found->front()->ast_node);
    if (!target) {
        if (found->front()->kind == DeclKind::Type && found->front()->introduced_scope) cls = found->front();
        return nullptr;
    }
    NodePtr named = deep_copy(*target);
    pin_type_names(st, *named, members);
    return type_in_instance(*named, *around, *primary, st.target_info(), /*in_body=*/true);
}

// `type`: null for a member that no path names.
struct BaseWithMember {
    NodePtr type;
    const Declaration* member = nullptr;
};

// The bases of `cls`, or of the class `instance` that is made of it, in which `name` is declared, by the types themselves:
// `Base<int>` for `struct D : Wrap<int>::type` and for the `Id<T>` of `D<int>`. A base whose type is not known is passed
// over. `of_template`: the bases that are made of this class template, which have the name themselves. `around`: `instance`
// is made of this template, in which `cls` is a class, `Wrap<int>` for `Wrap<int>::type`.
void bases_by_type(SymbolTable& st, const Declaration& cls, std::string_view name, const Node* instance, bool of_this_class,
                   bool in_lambda, const Declaration* of_template, std::vector<BaseWithMember>& out, const Declaration* around = nullptr,
                   int depth = 0) {
    SmallVec<const Node*, 4> specs;
    base_specs_of(&cls, specs);
    const Scope* const at = cls.introduced_scope ? cls.introduced_scope->parent : nullptr;
    for (const Node* const spec : specs) {
        if (!spec || spec->children.empty() || !spec->children[0] || spec->children[0]->kind == NodeKind::PackExpansion || depth > 64
            || (!of_this_class && st.base_spec_was_dependent(spec))) continue;
        NodePtr type = deep_copy(*spec->children[0]);
        pin_type_names(st, *type, at);
        if (around && type->kind == NodeKind::NameRef && at && at->find_direct(type->text)
            && at == scope_pred::class_body_of_template_params(around->introduced_scope)) {
            auto member = std::make_unique<Node>();   // `type` in `struct two : type {};` of `Wrap`: `Wrap<int>::type`
            member->kind = NodeKind::QualifiedName;
            member->children.push_back(deep_copy(*instance));
            member->children.push_back(std::make_unique<Node>());
            member->children[1]->kind = NodeKind::NameRef;
            member->children[1]->text = type->text;
            type = std::move(member);
        } else if (instance) {
            type = type_in_instance(*type, *instance, around ? *around : cls, st.target_info(), /*in_body=*/around != nullptr);
        }
        if (!type || member_lookup::names_template_param(*type, cls.introduced_scope)) continue;
        semantics::fold_template_arg_constants(*type, st.target_info());   // `cond_t<(sizeof(long) > 4), A, B>`
        const Declaration* nested = nullptr;
        for (int hop = 0; hop < 16 && !nested; ++hop) {
            const Node* const was = type.get();
            if (NodePtr named = member_type_of_template(st, *type, nested)) type = std::move(named);
            else if (!nested) reduce_inferred_alias_ids(type, st);
            if (type.get() == was) break;
        }
        if (const Node* const named = nested ? nullptr : peel_type_alias_chain(type.get(), st, at, st.instance_registry()); named && named != type.get())
            type = deep_copy(*named);
        const Node* const id = type->kind == NodeKind::QualifiedName && !type->children.empty() ? type->children.back().get() : type.get();
        const Declaration* of = nullptr;
        bool made = false;   // of a template
        const Node* const wrap = nested ? type->children[type->children.size() - 2].get() : nullptr;
        if (id->kind == NodeKind::TemplateId && id->children.size() > 1) {
            const Declaration* const primary = class_template_primary(*id->children[0]);
            if (!primary) continue;
            if (primary == of_template) {
                out.push_back({std::move(type), primary});
                continue;
            }
            std::vector<const Node*> args;
            for (const auto& a : id->children[1]->children) args.push_back(a.get());
            const SpecMatch pick = select_specialization(st, *primary, args);
            if (pick.undecided || pick.ambiguous || pick.constraint_undecided
                || !pick.spec_mapping.empty() || !pick.spec_pack_mapping.empty()) continue;
            made = !pick.spec;
            of = made ? primary : pick.spec;
        } else if (id->kind == NodeKind::NameRef && id->resolved_decl && id->resolved_decl->kind == DeclKind::Type) {
            of = id->resolved_decl;
        } else {
            of = nested;
        }
        Scope* in = of ? of->introduced_scope : nullptr;
        if (in && scope_pred::is_template_params(in)) in = scope_pred::class_body_of_template_params(in);
        if (!in) continue;
        if (const auto* const own = in->find_direct(name); own && !own->empty()) {
            const bool by_path = !of_template
                && std::all_of(own->begin(), own->end(), [&](const Declaration* d) { return d && is_named_by_path(*d, in_lambda); });
            if (!by_path) type = nullptr;
            out.push_back({std::move(type), own->front()});
            continue;
        }
        bases_by_type(st, *(in->owning_decl ? in->owning_decl : of), name, made ? type.get() : wrap, true, in_lambda, of_template, out,
                      wrap ? class_template_primary(*wrap->children[0]) : nullptr, depth + 1);
    }
}

// The one class among them; null also for two, where the name is ambiguous.
NodePtr base_by_type(SymbolTable& st, const Declaration& cls, std::string_view name, const Node* instance, bool of_this_class,
                     bool in_lambda, const Declaration* of_template = nullptr) {
    std::vector<BaseWithMember> bases;
    bases_by_type(st, cls, name, instance, of_this_class, in_lambda, of_template, bases);
    std::string first;
    for (const BaseWithMember& base : bases) {
        std::string spelled;
        if (!base.type || !canonical::spell(*base.type, spelled, st.target_info()) || (!first.empty() && spelled != first)) return nullptr;
        first = std::move(spelled);
    }
    return bases.empty() ? nullptr : std::move(bases.front().type);
}

// Is `s` the scope of a function, or of the initializer in `template <> int D<int>::h = w<char>;`?
bool is_scope_of_member_definition(const Scope& s) {
    return s.kind == ScopeKind::Function || (s.kind == ScopeKind::Block && s.ast_node && s.ast_node->kind == NodeKind::VarDecl);
}

// The `D<int>` of `template <> int D<int>::h() {...}`, a member of the class template `cls`; `definition` is its scope.
const Node* specialized_class(const Scope& definition, const Declaration& cls) {
    if (!definition.ast_node || !cls.is_template) return nullptr;
    for (const auto& child : definition.ast_node->children) {
        const Node* const name = child && child->kind == NodeKind::TemplateId && !child->children.empty() ? child->children[0].get() : child.get();
        if (!name || name->kind != NodeKind::QualifiedName) continue;
        for (const auto& c : name->children)
            if (c && c->kind == NodeKind::TemplateId && !c->children.empty() && class_template_primary(*c->children[0]) == &cls)
                return tree_has_dependent_name_ref(*c) ? nullptr : c.get();
    }
    return nullptr;
}

// Has `cls`, or a base of it, a base like `Wrap<long>::type`, which depends on no parameter and has no declaration yet?
bool has_base_without_declaration(SymbolTable& st, const Declaration& cls, bool of_one_class) {
    if (!cls.template_decl_node && is_or_derives_from(cls, st.classes_with_unnamed_base)) return true;
    std::vector<member_lookup::BaseEdge> edges;
    if (!member_lookup::direct_bases(&cls, edges)) return true;
    SmallVec<const Node*, 4> specs;
    base_specs_of(&cls, specs);
    const auto named = [](const Declaration* base) {   // the `B` of `using B = Base<long>` is no class
        return base && !(base->ast_node && ast_helpers::alias_target_of(*base->ast_node));
    };
    for (std::size_t i = 0; i < edges.size(); ++i)
        if (!named(edges[i].base) && !(specs[i] && (member_lookup::names_template_param(*specs[i], cls.introduced_scope)
                                                    || (!of_one_class && st.base_spec_was_dependent(specs[i]))))) return true;
    return false;
}

}  // namespace

NodePtr uninstantiated_base_with_type(SymbolTable& st, const Declaration* cls,
                                      std::string_view name, const Node* instance,
                                      bool or_alias) {
    bool unknown = false;
    return base_with_type(st, cls, name, instance, or_alias, /*unqualified=*/false, unknown);
}

bool is_or_derives_from(const Declaration& cls, const std::vector<Declaration*>& classes) {
    if (classes.empty()) return false;
    std::vector<const Declaration*> all{&cls};
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (std::find(classes.begin(), classes.end(), all[i]) != classes.end()) return true;
        for (const Declaration* const base : all[i]->bases)
            if (base && std::find(all.begin(), all.end(), base) == all.end()) all.push_back(base);
    }
    return false;
}

bool is_object_member_of_base_by_type(SymbolTable& st, const Declaration& cls, std::string_view name, bool of_this_class) {
    std::vector<BaseWithMember> bases;
    bases_by_type(st, cls, name, nullptr, of_this_class, /*in_lambda=*/true, nullptr, bases);
    return std::any_of(bases.begin(), bases.end(), [](const BaseWithMember& base) {
        return (base.member->kind == DeclKind::Variable || base.member->kind == DeclKind::Function) && !base.member->is_static_member; });
}

NodePtr uninstantiated_base_hiding(SymbolTable& st, const Scope* from,
                                   const Declaration* found, std::string_view name) {
    bool of_one_class = false;   // in `template <> int D<int>::f() {...}`
    bool in_lambda = false;
    const Scope* definition = nullptr;
    for (const Scope* s = from; s && !(found && s == found->owning_scope);
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        of_one_class = of_one_class || (s->ast_node && s->ast_node->is_concrete_member_specialization);
        if (is_scope_of_member_definition(*s)) definition = s;
        in_lambda = in_lambda || s->lambda_enclosing || (s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr);
        if (s->kind != ScopeKind::Class || !s->owning_decl) continue;
        if (s->owning_decl->name == name) return nullptr;   // the injected-class-name
        const Node* const instance = definition ? specialized_class(*definition, *s->owning_decl) : nullptr;
        const bool all = of_one_class || instance;
        bool unknown = false;
        if (NodePtr base = base_with_type(st, s->owning_decl, name, instance, /*or_alias=*/all, /*unqualified=*/true, unknown, all)) {
            reduce_inferred_alias_ids(base, st);   // the `Base<int>` of an `Id<T>`
            return base;
        }
        if (unknown || instance || has_base_without_declaration(st, *s->owning_decl, of_one_class))   // it may be of that base
            return !instance || is_instance_of_primary(st, *instance, *s->owning_decl)
                ? base_by_type(st, *s->owning_decl, name, instance, all, in_lambda) : nullptr;
    }
    return nullptr;
}

NodePtr base_of_template(SymbolTable& st, const Scope* from, const Declaration& tmpl) {
    bool of_one_class = false;
    const Scope* definition = nullptr;
    for (const Scope* s = from; s && s != tmpl.owning_scope; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        of_one_class = of_one_class || (s->ast_node && s->ast_node->is_concrete_member_specialization);
        if (is_scope_of_member_definition(*s)) definition = s;
        if (s->kind != ScopeKind::Class || !s->owning_decl) continue;
        if (s->owning_decl->name == tmpl.name) return nullptr;
        const Node* const instance = definition ? specialized_class(*definition, *s->owning_decl) : nullptr;
        if (instance && !is_instance_of_primary(st, *instance, *s->owning_decl)) return nullptr;
        if (NodePtr base = base_by_type(st, *s->owning_decl, tmpl.name, instance, of_one_class || instance, false, &tmpl)) return base;
    }
    return nullptr;
}

// Public thin wrapper over the file-local `collect_from_bases`, for a
// caller that already holds the class `Declaration` and so never needs
// the scope-chain walk `lookup()` performs — but still owes the
// inherited half of [class.member.lookup]. The `seen` diamond guard is
// an implementation detail no caller should have to reproduce.
// Own-scope members HIDE base ones, so a caller must consult
// `find_direct` first and fall back here only on a miss, exactly as the
// qualified-lookup step above does (#811).
void collect_class_base_members(const Declaration* cls,
                                std::string_view name,
                                std::vector<Declaration*>& out,
                                bool& ambiguous, bool* undecided,
                                bool inspect_primary_members, const SymbolTable* definition_st) {
    std::unordered_set<const Declaration*> seen;
    collect_from_bases(cls, name, out, seen, ambiguous, undecided,
                       /*qualifiers_only=*/false, definition_st,
                       /*excluded=*/nullptr, inspect_primary_members);
}

// #2589 — lookup.h. The base walk is `member_lookup::direct_bases`, the
// one reader of a class's base edges (template-instance bases through
// their own BaseSpec, the `virtual` flag), and a subobject is
// identified as member lookup identifies it: a virtual base by its
// class alone, a non-virtual one by its base-index path.
namespace {

// 1 = `d` has a non-static data member, 0 = it has none, -1 = unknown
// (no ClassDecl to read).
int class_declares_data_member(const Declaration* d) {
    if (!d || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl) {
        return -1;
    }
    return ast_helpers::field_decl_node_at(*d->ast_node, 0) ? 1 : 0;
}

struct BindingHolder {
    const Declaration* cls = nullptr;
    member_lookup::SubobjectId id;
};

void collect_binding_holders(const Declaration* cls,
                             const member_lookup::SubobjectId& self,
                             int depth, std::vector<BindingHolder>& out,
                             bool& unknown) {
    if (depth > 64) { unknown = true; return; }
    std::vector<member_lookup::BaseEdge> edges;
    if (!member_lookup::direct_bases(cls, edges)) unknown = true;
    for (std::uint32_t i = 0; i < edges.size(); ++i) {
        const member_lookup::BaseEdge& e = edges[i];
        if (!e.base || !e.scope || !e.cls || e.primary_scope) {
            unknown = true;
            continue;
        }
        member_lookup::SubobjectId child;
        child.cls = e.cls;
        if (e.is_virtual) {
            child.anchor = e.cls;
        } else {
            child.anchor = self.anchor;
            child.path = self.path;
            child.path.push_back(i);
        }
        const int has = class_declares_data_member(e.cls);
        if (has < 0) {
            unknown = true;
        } else if (has > 0) {
            bool dup = false;
            for (const BindingHolder& h : out) {
                if (h.cls == e.cls && h.id.anchor == child.anchor
                    && h.id.path == child.path) {
                    dup = true;  // a virtual base reached again
                    break;
                }
            }
            if (!dup) out.push_back({e.cls, child});
        }
        collect_binding_holders(e.cls, child, depth + 1, out, unknown);
    }
}

}  // namespace

void remember_class_of_template_id(const Node& written, const Declaration* primary, const Declaration* instance) {
    if (primary && instance && instance->kind == DeclKind::Type && scope_pred::is_class(instance->introduced_scope))
        classes_of_bases()[written.serial] = {primary, instance->introduced_scope};
}

StructuredBindingMemberClass structured_binding_member_class(
    const Declaration* e) {
    StructuredBindingMemberClass r;
    const int own = class_declares_data_member(e);
    if (own < 0) return r;
    std::vector<BindingHolder> holders;
    bool unknown = false;
    member_lookup::SubobjectId root;
    root.cls = e;
    collect_binding_holders(e, root, 0, holders, unknown);
    if (own > 0) {
        r.verdict = holders.empty() ? StructuredBindingMemberClass::Found
                                    : StructuredBindingMemberClass::Split;
        r.cls = e;
        return r;
    }
    if (holders.empty()) {
        if (unknown) return r;
        r.verdict = StructuredBindingMemberClass::Found;
        r.cls = e;
        return r;
    }
    for (const BindingHolder& h : holders) {
        if (h.cls != holders[0].cls) {
            r.verdict = StructuredBindingMemberClass::Split;
            return r;
        }
    }
    if (holders.size() > 1) {
        r.verdict = StructuredBindingMemberClass::Ambiguous;
        r.cls = holders[0].cls;
        return r;
    }
    // One holder, but an unreadable base elsewhere may hold more.
    if (unknown) return r;
    r.verdict = StructuredBindingMemberClass::Found;
    r.cls = holders[0].cls;
    return r;
}

int decomposed_member_count(const Declaration* e) {
    const StructuredBindingMemberClass holder = structured_binding_member_class(e);
    if (holder.verdict != StructuredBindingMemberClass::Found || !holder.cls || !holder.cls->ast_node) return -1;
    int count = 0;
    while (ast_helpers::field_decl_node_at(*holder.cls->ast_node, static_cast<std::size_t>(count))) ++count;
    return count;
}

void class_template_base_instance_scopes(const Declaration* derived,
                                         const Declaration* base,
                                         std::vector<Scope*>& out) {
    if (!derived || !base || !base->owning_scope) return;
    SmallVec<const Node*, 4> specs;
    base_specs_of(derived, specs);
    for (const Node* bs : specs) {
        Scope* s = base_spec_instance_scope(*bs, base);
        if (s && std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(s);
        }
    }
}

void using_declared_instance_scopes(SymbolTable& st,
                                    const Declaration* derived,
                                    std::string_view member,
                                    const Declaration* primary,
                                    std::vector<Scope*>& out) {
    if (!derived || !derived->ast_node || !primary || member.empty()
        || derived->ast_node->kind != NodeKind::ClassDecl) {
        return;
    }
    for (const auto& c : derived->ast_node->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& u : c->children) {
            if (!u || u->kind != NodeKind::UsingDecl
                || u->keyword_id == KeywordId::Enum || u->children.empty()
                || !u->children[0]
                || u->children[0]->kind != NodeKind::QualifiedName) {
                continue;
            }
            // `using Q::member;` — the QualifiedName's last component
            // is the member, the one before it the qualifier.
            const Node& qn = *u->children[0];
            if (qn.children.size() < 2 || !qn.children.back()
                || !qn.children[qn.children.size() - 2]) {
                continue;
            }
            if (declared_name_of(*qn.children.back(), st) != member) {
                continue;
            }
            const Node& qualifier = *qn.children[qn.children.size() - 2];
            const auto add = [&](Scope* s) {
                if (s && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
            };
            add(written_template_id_instance_scope(qualifier, primary));
            // `using Two::f;` with `struct Two : A<5> {}`: the instance that has the `f` of `Two`.
            const Declaration* const cls = qualifier.kind == NodeKind::NameRef ? qualifier.resolved_decl : nullptr;
            if (!cls || cls->kind != DeclKind::Type || !scope_pred::is_class(cls->introduced_scope)) continue;
            std::vector<Declaration*> members;
            append_qualified_member_set(cls->introduced_scope, member, members);
            for (const Declaration* const m : members) {
                const Declaration* const owner = m->owning_scope ? m->owning_scope->owning_decl : nullptr;
                if (owner && owner->specialization_of == primary && scope_pred::is_class(m->owning_scope)) add(m->owning_scope);
            }
        }
    }
}

bool LookupResult::is_type_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (!is_type_decl(*d) && !is_type_param_decl(*d)) return false;
    }
    return true;
}

bool LookupResult::is_value_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (!is_value_decl(*d) && !is_value_param_decl(*d)) return false;
    }
    return true;
}

void discard_hidden_tags(LookupResult& found) {
    auto& all = found.candidates;
    if (all.size() < 2 || found.is_ambiguous) return;
    const auto is_object = [](const Declaration* d) { return d && (d->kind == DeclKind::Variable || d->kind == DeclKind::Enumerator); };
    const std::vector<const Declaration*> before(all.begin(), all.end());
    all.erase(std::remove_if(all.begin(), all.end(), [&](const Declaration* d) {
        return d && d->kind == DeclKind::Type && !d->is_template && d->ast_node
            && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl)
            && std::any_of(before.begin(), before.end(), [&](const Declaration* o) {
                   return is_object(o) && o->owning_scope == d->owning_scope; });
    }), all.end());
}

bool LookupResult::is_function_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (!d || d->kind != DeclKind::Function) return false;
    }
    return true;
}

bool LookupResult::is_namespace_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (d->kind != DeclKind::Namespace) return false;
    }
    return true;
}

// Dedupe a candidate list for forward-vs-body class declarations of
// the same name: when both an empty-class-scope (forward decl) and a
// body-bearing class-scope Decl exist for the same Type name, drop
// the forward. CB-58: a single-component NameRef lookup for a class
// name in a namespace that has both `class X;` and `class X { ... };`
// otherwise returned BOTH Decls — the resolver's "single candidate
// → pin" gate then bailed (size > 1) and downstream member access
// on an `auto`-deduced lvalue of type `X` failed at IR time because
// the type's NameRef was left without a `resolved_decl` and the
// lowerer couldn't pick which X to use.
//
// `using m = n::m;` beside `using n::m;`: two declarations of one class ([basic.lookup.general]/4). The class itself is kept.
static void drop_aliases_of_a_candidate(const SymbolTable& st, std::vector<const Declaration*>& cands) {
    static thread_local bool inside = false;   // (`typedef m m;` asks for `m`.)
    if (inside) return;
    const auto is_alias = [](const Declaration* d) {
        const Node* const target = !d->is_template && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && (target->kind == NodeKind::NameRef || target->kind == NodeKind::QualifiedName);
    };
    if (std::none_of(cands.begin(), cands.end(), is_alias)) return;
    if (std::none_of(cands.begin(), cands.end(), [](const Declaration* d) { return d->introduced_scope; })) return;
    inside = true;
    const std::vector<const Declaration*> all = cands;
    cands.erase(std::remove_if(cands.begin(), cands.end(), [&](const Declaration* d) {
        const Scope* const named = is_alias(d) ? alias_target_scope(const_cast<SymbolTable&>(st), d) : nullptr;
        return named && std::any_of(all.begin(), all.end(), [&](const Declaration* o) { return o->introduced_scope == named; });
    }), cands.end());
    inside = false;
}

void prefer_body_bearing_types(const SymbolTable& st, std::vector<const Declaration*>& cands) {
    if (cands.size() < 2) return;
    bool all_types = true;
    for (const Declaration* d : cands) {
        if (!d || !is_type_decl(*d)) { all_types = false; break; }
    }
    if (!all_types) return;
    drop_aliases_of_a_candidate(st, cands);
    // For each pair (i, j) where i has empty introduced_scope and j
    // has the same name + non-empty introduced_scope, drop i.
    std::vector<const Declaration*> kept;
    kept.reserve(cands.size());
    for (std::size_t i = 0; i < cands.size(); ++i) {
        const Declaration* di = cands[i];
        Scope* si = di ? di->introduced_scope : nullptr;
        const bool i_empty = si && si->by_name.empty();
        bool shadowed = false;
        if (i_empty) {
            for (std::size_t j = 0; j < cands.size(); ++j) {
                if (i == j) continue;
                const Declaration* dj = cands[j];
                if (!dj || dj->name != di->name) continue;
                Scope* sj = dj->introduced_scope;
                if (sj && !sj->by_name.empty()) { shadowed = true; break; }
            }
        }
        if (!shadowed) kept.push_back(di);
    }
    cands = std::move(kept);
}

// #1242 — see lookup.h. One helper, so no site invents its own reading
// of the flag.
bool is_global_qualified_name(const Node& n) {
    if (n.is_global_qualified) return true;
    // The parser stamps the NAME the `::` introduced; the skeleton
    // composer may wrap that name in a `TemplateId` afterwards
    // (`::tmpl<int>(1)`), so a TemplateId callee carries the flag on
    // its head, not on itself (#1242 review, finding 2).
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        return n.children[0]->is_global_qualified;
    }
    return false;
}

void apply_global_qualifier(const SymbolTable& st, const Node& name_node,
                            LookupRequest& req) {
    if (!is_global_qualified_name(name_node)) {
        const Node* first = &name_node;
        if (first->kind == NodeKind::QualifiedName && !first->children.empty())
            first = first->children[0].get();
        const Declaration* d = first && first->kind == NodeKind::NameRef && first->replaces_template_param
            ? first->resolved_decl : nullptr;
        if (d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias) && d->owning_scope) {
            req.from_scope = d->owning_scope;
            // The body of a template stands in front of a local class that
            // is its argument.
            req.declared_before_order = std::numeric_limits<std::uint32_t>::max();
        }
        return;
    }
    req.from_scope = const_cast<Scope*>(&st.root());
    req.global_qualified = true;
    // Root the WALK at the global namespace, but keep the use site's
    // TU: `req.tu = 0` switched OFF #798's TU-local filtering, so
    // under `--program` a `::f` bound to ANOTHER TU's file-static `f`
    // (clang 42, prefix 42, first patch 233 — the #1242 review's
    // two-TU program, pinned by tests/unit/program/
    // global_qualified_static_other_tu).
    req.tu = name_node.tu_index;
}

// See lookup.h.
bool scope_of_a_concept(const Scope* scope) {
    const Node* n = scope ? scope->ast_node.get() : nullptr;
    return n && n->kind == NodeKind::TemplateDecl
        && std::any_of(n->children.begin(), n->children.end(), [](const NodePtr& c) {
               return c && c->kind == NodeKind::ConceptDecl;
           });
}

// Does a qualified name in `n` begin with `name`?
static bool writes_qualifier(const Node& n, std::string_view name) {
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]) {
        const Node* head = n.children[0].get();
        if (head->kind == NodeKind::TemplateId && !head->children.empty() && head->children[0])
            head = head->children[0].get();
        if (head->kind == NodeKind::NameRef && head->text == name) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && writes_qualifier(*c, name);
    });
}

bool is_of_std(const Scope* s) {
    while (s && s->parent && s->parent->kind != ScopeKind::Global) s = s->parent;
    const auto* const named = s && s->parent ? s->parent->find_direct("std") : nullptr;
    return named && std::any_of(named->begin(), named->end(), [&](const Declaration* d) {
        return d && d->kind == DeclKind::Namespace && d->introduced_scope == s; });
}

// `using namespace std;` beside `int size = 42;`: whether a header of `std` declares `size` depends on the library, and
// those here show more names than others do. The program means its own, where it is declared before `at_order`. (Functions
// of both are for overload resolution.)
static bool drop_names_of_std(std::vector<const Declaration*>& found, std::uint32_t at_order) {
    if (found.size() < 2 || !at_order) return false;
    if (std::all_of(found.begin(), found.end(), [&](const Declaration* d) { return !d || d->owning_scope == found[0]->owning_scope; }))
        return false;
    const auto of_std = [&](const Declaration* d) { return d && is_of_std(d->owning_scope); };
    bool only_functions = true, any_own = false;
    for (const Declaration* d : found) {
        if (!d || of_std(d)) continue;
        if (!d->ast_node || point_of_declaration(d) >= at_order) return false;
        any_own = true;
        only_functions = only_functions && d->kind == DeclKind::Function;
    }
    if (!any_own) return false;
    const auto end = std::remove_if(found.begin(), found.end(), [&](const Declaration* d) {
        return of_std(d) && !(only_functions && d->kind == DeclKind::Function); });
    const bool dropped = end != found.end();
    found.erase(end, found.end());
    return dropped;
}

LookupResult lookup(const SymbolTable& st, const LookupRequest& req) {
    LookupResult result;
    if (req.path.empty() || !req.from_scope) return result;

    // #798 — which TU is asking. An explicit `req.tu` (set from the very
    // node being resolved) wins; otherwise the starting scope answers,
    // since scope_builder stamped every function / block / class scope
    // with the TU whose text it was built from. Namespace and Global
    // scopes carry 0 on purpose — under `--program` they are shared, so
    // a lookup starting THERE has no TU context and filters nothing.
    std::uint32_t tu = req.tu;
    if (tu == 0) tu = req.from_scope->tu_index;

    if (req.global_qualified && req.path.size() == 1) {
        std::vector<Declaration*> direct;
        const auto* hit = qualified_direct_members(req.from_scope, req.path[0], direct, tu);
        if (hit) {
            for (const Declaration* d : *hit)
                if (visible_in_tu(d, tu) && visible_before(req.from_scope, d, tu, req.declared_before_order))
                    result.candidates.push_back(d);
        }
        if (result.candidates.empty()) {
            std::vector<Declaration*> nominated;
            std::unordered_set<const Scope*> seen;
            collect_from_using_directives(req.from_scope, req.path[0], nominated, seen, tu, req.declared_before_order);
            result.candidates.assign(nominated.begin(), nominated.end());
        }
        prefer_body_bearing_types(st, result.candidates);
        drop_replaced_c_functions(result.candidates);
        result.is_ambiguous = qualified_mixed_ambiguity(result.candidates);
        return result;
    }

    // First component: scope chain. `scratch` must outlive every use of
    // `first` below — the multi-component loop iterates it while
    // `alias_target_scope` runs a nested walk_chain (#387).
    bool first_ambiguous = false;
    WalkScratch scratch;
    scratch.declared_before_order = req.declared_before_order;
    scratch.lambda_template_stop = req.lambda_template_stop;
    scratch.unevaluated_operand = req.unevaluated_operand;
    scratch.global_qualified = req.global_qualified;
    scratch.qualifiers_only = req.path.size() > 1;
    scratch.definition_st = (req.definition_context || scratch.qualifiers_only) ? &st : nullptr;
    for (const Scope* s = req.from_scope; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->ast_node && s->ast_node->is_concrete_member_specialization) {
            scratch.definition_st = nullptr;
            break;
        }
    }
    const auto* first = walk_chain(req.from_scope, req.path[0],
                                    first_ambiguous, scratch, tu);
    // A requirement is evaluated where its concept is used, but a namespace
    // it names (`ranges::swap(a, b)` in a concept of `std`) is the one its
    // definition sees ([temp.res.general]/1). A type may stand for a template
    // parameter, so a type found at the use is kept unless the concept writes
    // the name itself. So is what a single name
    // finds there: only one the use does not see is read at the definition.
    WalkScratch at_definition;
    const bool in_requirement = req.from_scope->ast_node
        && req.from_scope->ast_node->kind == NodeKind::RequiresExpr
        && req.from_scope->ast_node->requires_definition_scope;
    if (in_requirement && req.path.size() == 1 && !first) {
        at_definition.definition_st = scratch.definition_st;
        bool ambiguous = false;
        const auto* written = walk_chain(req.from_scope->ast_node->requires_definition_scope,
                                         req.path[0], ambiguous, at_definition, tu);
        if (written && !ambiguous && std::all_of(written->begin(), written->end(), [](const Declaration* d) {
                return d && (d->kind == DeclKind::Variable || d->kind == DeclKind::Function);
            })) {
            first = written;
        }
    }
    if (in_requirement && req.path.size() > 1) {
        const auto names_namespace = [](const std::vector<Declaration*>& found) {
            return !found.empty() && std::all_of(found.begin(), found.end(), [](const Declaration* d) {
                return d && d->kind == DeclKind::Namespace;
            });
        };
        at_definition.qualifiers_only = true;
        at_definition.definition_st = scratch.definition_st;
        bool ambiguous = false;
        // `r::f(t)` written in a concept: the class or namespace `r` around
        // the concept, whatever the use calls `r`.
        const Node& requirement = *req.from_scope->ast_node;
        const bool by_concept = scope_of_a_concept(requirement.requires_definition_scope)
            && writes_qualifier(requirement, req.path[0]);
        const auto names_type = [](const std::vector<Declaration*>& found) {
            return !found.empty() && std::all_of(found.begin(), found.end(), [](const Declaration* d) {
                return d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias);
            });
        };
        const auto* written = !first || by_concept || names_namespace(*first)
            ? walk_chain(requirement.requires_definition_scope,
                         req.path[0], ambiguous, at_definition, tu)
            : nullptr;
        if (written && !ambiguous && (names_namespace(*written) || (by_concept && names_type(*written)))) {
            first = written;
            first_ambiguous = false;
        }
    }
    // `::x::v`: the `x` of the file hides that of a namespace a using-directive names ([namespace.qual]/2).
    std::vector<Declaration*> of_the_file;
    if (req.global_qualified && first && first->size() > 1) {
        std::vector<Declaration*> storage;
        if (const auto* own = qualified_direct_members(req.from_scope, req.path[0], storage, tu))
            for (Declaration* d : *own)
                if (visible_in_tu(d, tu) && visible_before(req.from_scope, d, tu, req.declared_before_order)
                    && d->kind != DeclKind::Function && d->kind != DeclKind::Variable) of_the_file.push_back(d);
        if (!of_the_file.empty()) {
            first = &of_the_file;
            first_ambiguous = false;
        }
    }
    if (!first) {
        if (scratch.excluded_dependent_base) {
            WalkScratch full;
            full.inspect_primary_members = true;
            full.lambda_template_stop = req.lambda_template_stop;
            full.unevaluated_operand = req.unevaluated_operand;
            bool ambiguous = false;
            const auto* member = walk_chain(req.from_scope, req.path[0], ambiguous, full, tu);
            if (member && !ambiguous) {
                result.dependent_base_only = !member->empty();
                for (const Declaration* d : *member)
                    if (!d || !d->owning_scope || !scope_pred::is_class(d->owning_scope))
                        result.dependent_base_only = false;
            }
        }
        return result;
    }
    if (first_ambiguous) result.is_ambiguous = true;

    if (req.path.size() == 1) {
        result.candidates.assign(first->begin(), first->end());
        if (drop_names_of_std(result.candidates, req.declared_before_order)) result.is_ambiguous = false;
        prefer_body_bearing_types(st, result.candidates);
        drop_replaced_c_functions(result.candidates);
        return result;
    }

    // Subsequent components: each prior result must be a scope-introducing
    // declaration we can step into. Ambiguous (>1) is allowed only if all
    // share the same introduced scope — otherwise we'd need union lookup,
    // which is a step-7 problem. Forward + body class declarations get
    // separate empty / full class scopes; prefer the non-empty one. See
    // the matching note at the second-loop entry below.
    const Scope* current = nullptr;
    bool first_conflict = false;
    for (const Declaration* d : *first) {
        // [basic.lookup.qual]/1 — a nested-name-specifier component
        // is never a function or a variable; only types, namespaces
        // and aliases can continue the chain. A constructor registers
        // under the class's own name, so from inside the class (where
        // #125 parks out-of-line member scopes) `W::at` used to step
        // into the CTOR's function scope and lose the member (#561).
        if (d->kind == DeclKind::Function
            || d->kind == DeclKind::Variable) {
            continue;
        }
        Scope* d_scope = d->introduced_scope;
        if (!d_scope) d_scope = alias_target_scope(const_cast<SymbolTable&>(st), d);
        if (!d_scope) continue;
        if (!current) { current = d_scope; continue; }
        if (current == d_scope) continue;
        const bool cur_empty = current->by_name.empty();
        const bool d_empty = d_scope->by_name.empty();
        if (cur_empty && !d_empty) { current = d_scope; continue; }
        if (!cur_empty && d_empty) { continue; }
        first_conflict = true;
        break;
    }
    if (first_conflict) {
        result.is_ambiguous = true;
        return result;
    }
    if (!current) return result;  // not a namespace/class

    for (std::size_t i = 1; i < req.path.size(); ++i) {
        std::vector<Declaration*> direct_storage;
        const auto* hit = qualified_direct_members(current, req.path[i],
                                                   direct_storage, tu);
        // A class TEMPLATE's Declaration introduces the TemplateParams
        // wrapper, not the class body — stepping into `A` for `A::f`
        // (or `A<int>::f`) lands in a scope holding only `T`, and the
        // component lookup missed. Descend into its Class child, the
        // same shape `collect_from_bases` uses for a class-template
        // base (#543). On a miss only: the wrapper's own names (the
        // template parameters) still hide the body's.
        if (!hit) {
            if (const Scope* body =
                    scope_pred::class_body_of_template_params(current)) {
                current = body;
                hit = current->find_direct(req.path[i]);
            }
        }
        // #798: a qualified step must not reach another TU's TU-local
        // member either — `ns::helper` where `helper` is TU 3's
        // namespace-scope `static` is not a name TU 5 can spell. Same
        // one-sided rule as the unqualified walk: an emptied hit falls
        // through to the base / using-directive paths below.
        std::vector<Declaration*> tu_hits;
        if (hit && has_foreign_tu_local(*hit, tu)) {
            for (Declaration* d : *hit) {
                if (visible_in_tu(d, tu)) tu_hits.push_back(d);
            }
            hit = tu_hits.empty() ? nullptr : &tu_hits;
        }
        // #2694 — what a later `using a::g;` brings into the namespace is
        // not a member of it here ([namespace.udecl]/1). Kept when nothing
        // else is left, as `lookup_declared_before` does.
        std::vector<Declaration*> early_hits;
        const std::vector<Declaration*>* late_hit = nullptr;
        if (hit && req.declared_before_order && scope_pred::is_namespace_like(current)) {
            for (Declaration* d : *hit)
                if (d && visible_before(current, d, tu, req.declared_before_order)) early_hits.push_back(d);
            late_hit = hit;
            hit = early_hits.empty() ? nullptr : &early_hits;
        }
        // w10 (#1788 #1791) — `D::f` names the class's OWN set as the
        // one producer builds it (append_class_own_entries): own
        // declarations ahead of using-introduced functions, a
        // class-template base's using-declared functions as its
        // instance's overload set.
        std::vector<Declaration*> own_hits;
        if (hit && scope_pred::is_class(current)) {
            append_class_own_entries(current, current->owning_decl, *hit,
                                     own_hits);
            hit = own_hits.empty() ? nullptr : &own_hits;
        }
        // Qualified lookup into a class searches the base-class
        // subobject lattice ([class.qual]/[class.member.lookup]):
        // `Derived::name` finds members inherited from Base. The
        // scope-step only consults the class's OWN scope via
        // `find_direct`; on a miss, walk the (transitive) bases the
        // same way the unqualified `walk_chain` path does. A name
        // present in the derived's own scope hides the base's, so we
        // only descend into bases when the own-scope lookup misses.
        std::vector<Declaration*> base_hits;
        if (!hit && scope_pred::is_class(current)
            && current->owning_decl) {
            std::unordered_set<const Declaration*> seen;
            bool base_ambiguous = false;
            collect_from_bases(current->owning_decl, req.path[i],
                               base_hits, seen, base_ambiguous);
            if (base_ambiguous) {
                result.is_ambiguous = true;
                return result;
            }
            if (!base_hits.empty()) hit = &base_hits;
        }
        // Qualified lookup into a namespace follows its using-directives
        // ([namespace.qual]): `M::g` finds `g` when M contains
        // `using namespace N;` and N declares g. The own-scope hit hides
        // the nominated ones, so this only runs when `find_direct` missed.
        std::vector<Declaration*> ud_hits;
        if (!hit && scope_pred::is_namespace_like(current)) {
            std::unordered_set<const Scope*> seen_ns;
            collect_from_using_directives(current, req.path[i], ud_hits,
                                          seen_ns, tu, req.declared_before_order);
            if (!ud_hits.empty()) hit = &ud_hits;
        }
        if (!hit) hit = late_hit;
        if (!hit) return {};
        if (i + 1 == req.path.size()) {
            result.candidates.assign(hit->begin(), hit->end());
            prefer_body_bearing_types(st, result.candidates);
            if (scope_pred::is_namespace_like(current))
                result.is_ambiguous = qualified_mixed_ambiguity(result.candidates);
            return result;
        }
        // Step further: pick the next scope-introducing decl.
        // Re-opened namespaces register one Declaration per re-open
        // (`namespace std::ranges { … }` appearing twice in a TU
        // yields two `ranges` Declarations) while sharing a single
        // `introduced_scope` — the canonical body. Walk all
        // candidates and accept them as long as every scope-bearer
        // points at the SAME body; only flag ambiguity when two
        // distinct bodies appear (a structural conflict).
        //
        // Class templates and plain classes split into a forward
        // declaration (`class X;` — empty class scope) plus the
        // body-bearing redeclaration (`class X { … };` — full
        // class scope). Both register separate Declarations with
        // separate `introduced_scope`s. Prefer the body-bearing
        // scope (non-empty `by_name`) so a qualified lookup like
        // `std::strong_ordering::less` continues into the scope
        // where `less` actually lives. Without this, mixing
        // forward + body decls of the same name in a namespace
        // tripped `is_ambiguous` here and the leaf-component
        // lookup never ran.
        const Scope* next = nullptr;
        bool conflict = false;
        for (const Declaration* d : *hit) {
            if (!d) continue;
            Scope* d_scope = d->introduced_scope;
            if (!d_scope) d_scope = alias_target_scope(const_cast<SymbolTable&>(st), d);
            if (!d_scope) continue;
            if (!next) { next = d_scope; continue; }
            if (next == d_scope) continue;
            // Different scope object — favour the one with members.
            const bool next_empty = next->by_name.empty();
            const bool d_empty = d_scope->by_name.empty();
            if (next_empty && !d_empty) { next = d_scope; continue; }
            if (!next_empty && d_empty) { continue; }
            // Both empty or both non-empty — genuine ambiguity.
            conflict = true;
            break;
        }
        if (conflict) {
            result.is_ambiguous = true;
            return result;
        }
        if (!next) return {};
        current = next;
    }
    return result;
}

// #2638 / #2612 — see lookup.h. The walk applies `visible_before` to
// every entry once `declared_before_order` is set: an import is judged by
// its own position (`Scope::using_origins` — however early its target
// was declared), a block / function-scope declaration by its
// declaration's. One-sided: when the cut leaves NOTHING, the ordinary
// (unfiltered) result is kept — cpplet accepts a call to a function
// declared only later (#682 `NoneVisible::KeepAll`), and refusing it is
// a diagnostics change, not this fix.
LookupResult lookup_declared_before(const SymbolTable& st,
                                    const LookupRequest& req,
                                    std::uint32_t at_order) {
    if (at_order == 0 || req.path.size() != 1 || req.declared_before_order != 0) {
        return lookup(st, req);
    }
    LookupRequest at = req;
    at.declared_before_order = at_order;
    LookupResult res = lookup(st, at);
    if (res.found_any()) return res;
    LookupResult all = lookup(st, req);
    return all.found_any() ? all : res;
}

// Beside what is declared at `at_order`: `v` of a namespace that declares it only behind. (Functions are for the
// overload resolution, that knows which declarations are of one function.)
static void drop_later_of_other_namespaces(std::vector<const Declaration*>& found, std::uint32_t at_order) {
    if (found.size() < 2) return;
    const auto is_later = [&](const Declaration* d) {
        return d && d->ast_node && !d->is_compiler_builtin && scope_pred::is_namespace_like(d->owning_scope)
            && point_of_declaration(d) >= at_order;
    };
    const std::vector<const Declaration*> all = found;
    found.erase(std::remove_if(found.begin(), found.end(), [&](const Declaration* d) {
        return is_later(d) && d->kind != DeclKind::Function
            && std::none_of(all.begin(), all.end(), [&](const Declaration* o) {
                   return o && o->owning_scope == d->owning_scope && !is_later(o); });
    }), found.end());
}

// #1601 r2 — [basic.lookup.unqual]/1 + [basic.scope.pdecl]: see
// lookup.h. The position rule is `drop_declarations_after`'s (#682,
// overload_candidates.cpp): only a namespace-scope declaration with a stamped
// `tu_order` has a position; a class member, a builtin, a declaration
// with no AST node is EXEMPT (a complete-class context sees members
// declared later) and, when present, stops the climb.
LookupResult lookup_visible_at(const SymbolTable& st,
                               const LookupRequest& req_in,
                               std::uint32_t at_order) {
    if (at_order == 0 || req_in.path.size() != 1) return lookup(st, req_in);
    // The climb below re-asks with the same point-of-declaration cut.
    LookupRequest req = req_in;
    if (req.declared_before_order == 0) req.declared_before_order = at_order;
    LookupResult res = lookup_declared_before(st, req_in, at_order);
    LookupRequest up = req;
    // The namespaces that the climb asks from are those of every unit.
    if (up.tu == 0 && up.from_scope) up.tu = up.from_scope->tu_index;
    LookupResult cur = res;
    // Each hop strictly climbs one namespace; 64 is a nesting backstop.
    for (int hop = 0; hop < 64; ++hop) {
        if (cur.is_ambiguous || cur.candidates.empty()) return res;
        const Scope* home = nullptr;
        for (const Declaration* d : cur.candidates) {
            if (!d || !d->ast_node || d->is_compiler_builtin
                || !d->owning_scope) {
                return cur;                       // exempt → keep
            }
            const ScopeKind k = d->owning_scope->kind;
            if (k != ScopeKind::Global && k != ScopeKind::Namespace) {
                return cur;                       // exempt → keep
            }
            const std::uint32_t pos = point_of_declaration(d);
            if (pos == 0 || pos < at_order) {            // visible
                drop_later_of_other_namespaces(cur.candidates, at_order);
                return cur;
            }
            if (home && home != d->owning_scope) return res;
            home = d->owning_scope;
        }
        // Every candidate is declared AFTER `at_order`, all in `home`:
        // at that point the name is not declared in `home` yet, so the
        // walk goes on outward — only when `home` is on the asking
        // scope's own chain (a using-directive that nominated `home`
        // from elsewhere is not climbed through).
        auto on_asking_chain = [&](const Scope* h) {
            for (const Scope* s = up.from_scope; s; s = s->parent) {
                if (s == h) return true;
            }
            return false;
        };
        // A member of an inline (or unnamed) namespace reached from
        // OUTSIDE it is a member of its enclosing namespace for this
        // question ([namespace.def]/8): fold it outward only up to the
        // first scope on the asking chain, and climb from THAT scope's
        // parent. A use INSIDE it (the inline namespace is on the chain
        // itself) climbs from the inline namespace's own parent, whose
        // earlier declarations it sees.
        while (!on_asking_chain(home) && home->is_inline_namespace
               && home->parent) {
            home = home->parent;
        }
        const bool on_chain = on_asking_chain(home);
        if (!on_chain || !home->parent) return res;
        up.from_scope = home->parent;
        cur = lookup(st, up);
    }
    return res;
}
