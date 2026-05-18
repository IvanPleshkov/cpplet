#include "semantics/lookup.h"

#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace {

bool is_type_decl(const Declaration& d) {
    return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias;
}

bool is_value_decl(const Declaration& d) {
    return d.kind == DeclKind::Variable
        || d.kind == DeclKind::Function
        || d.kind == DeclKind::Enumerator;
}

// Walk the (transitive) public bases of a Class scope's `owning_decl`,
// collecting any direct hits for `name` from each base's class scope.
// `out` is appended in declaration order. `seen` guards against
// revisiting a class through a diamond — a virtual base reached twice
// contributes the same Declarations both times and we'd double-count
// without it. Sets `ambiguous` when two different base paths produce
// distinct Declarations for the same name (the standard's
// [class.member.lookup] ambiguity rule, narrowed to non-static names
// here since static / type-name members would unify across paths).
void collect_from_bases(const Declaration* cls,
                        std::string_view name,
                        std::vector<Declaration*>& out,
                        std::unordered_set<const Declaration*>& seen,
                        bool& ambiguous) {
    if (!cls) return;
    for (Declaration* base : cls->bases) {
        if (!base) continue;
        if (!seen.insert(base).second) continue;
        if (Scope* base_scope = base->introduced_scope) {
            if (const auto* hit = base_scope->find_direct(name)) {
                for (Declaration* d : *hit) {
                    bool dup = false;
                    for (Declaration* e : out) {
                        if (e == d) { dup = true; break; }
                    }
                    if (dup) continue;
                    // Same name reaching us from two unrelated paths
                    // is ambiguous unless the Declaration is shared
                    // (e.g. a static member or a virtual-base member).
                    // We approximate "shared" by Declaration identity:
                    // if `out` already has a *different* Declaration
                    // with this name, mark ambiguous.
                    if (!out.empty()) ambiguous = true;
                    out.push_back(d);
                }
            }
        }
        collect_from_bases(base, name, out, seen, ambiguous);
    }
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
thread_local std::vector<Declaration*> tls_union;
const std::vector<Declaration*>* walk_chain(const Scope* from,
                                            std::string_view name,
                                            bool& ambiguous_out) {
    for (const Scope* s = from; s != nullptr; s = s->parent) {
        const auto* direct = s->find_direct(name);
        const bool has_using = !s->using_directives.empty();
        const bool has_bases = (s->kind == ScopeKind::Class
                                 && s->owning_decl
                                 && !s->owning_decl->bases.empty());
        if (!has_using && !has_bases) {
            if (direct) return direct;
            continue;
        }
        // Union: collect direct + each using-directive's direct +
        // inherited names from class bases (transitively).
        tls_union.clear();
        if (direct) {
            for (Declaration* d : *direct) tls_union.push_back(d);
        }
        for (const Scope* ud : s->using_directives) {
            if (!ud) continue;
            const auto* udh = ud->find_direct(name);
            if (!udh) continue;
            for (Declaration* d : *udh) {
                bool dup = false;
                for (Declaration* e : tls_union) {
                    if (e == d) { dup = true; break; }
                }
                if (!dup) tls_union.push_back(d);
            }
        }
        if (has_bases) {
            const std::size_t before = tls_union.size();
            std::unordered_set<const Declaration*> seen;
            bool base_ambiguous = false;
            collect_from_bases(s->owning_decl, name, tls_union,
                                seen, base_ambiguous);
            // Ambiguity rule: the class's own direct hit always
            // wins over inherited ones (a derived member hides a
            // base member). Only flag ambiguous when no own member
            // was present AND distinct base paths disagreed.
            if (before == 0 && base_ambiguous) ambiguous_out = true;
        }
        if (!tls_union.empty()) return &tls_union;
    }
    return nullptr;
}

}  // namespace

bool LookupResult::is_type_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (!is_type_decl(*d)) return false;
    }
    return true;
}

bool LookupResult::is_value_only() const {
    if (candidates.empty()) return false;
    for (const Declaration* d : candidates) {
        if (!is_value_decl(*d)) return false;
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

LookupResult lookup(const SymbolTable& /*st*/, const LookupRequest& req) {
    LookupResult result;
    if (req.path.empty() || !req.from_scope) return result;

    // First component: scope chain.
    bool first_ambiguous = false;
    const auto* first = walk_chain(req.from_scope, req.path[0],
                                    first_ambiguous);
    if (!first) return result;
    if (first_ambiguous) result.is_ambiguous = true;

    if (req.path.size() == 1) {
        for (const Declaration* d : *first) result.candidates.push_back(d);
        return result;
    }

    // Subsequent components: each prior result must be a scope-introducing
    // declaration we can step into. Ambiguous (>1) is allowed only if all
    // share the same introduced scope — otherwise we'd need union lookup,
    // which is a step-7 problem.
    const Scope* current = nullptr;
    for (const Declaration* d : *first) {
        if (!d->introduced_scope) continue;
        if (current && current != d->introduced_scope) {
            result.is_ambiguous = true;
            return result;
        }
        current = d->introduced_scope;
    }
    if (!current) return result;  // not a namespace/class

    for (std::size_t i = 1; i < req.path.size(); ++i) {
        const auto* hit = current->find_direct(req.path[i]);
        if (!hit) return {};
        if (i + 1 == req.path.size()) {
            for (const Declaration* d : *hit) result.candidates.push_back(d);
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
        const Scope* next = nullptr;
        for (const Declaration* d : *hit) {
            if (!d || !d->introduced_scope) continue;
            if (next && next != d->introduced_scope) {
                result.is_ambiguous = true;
                return result;
            }
            next = d->introduced_scope;
        }
        if (!next) return {};
        current = next;
    }
    return result;
}
