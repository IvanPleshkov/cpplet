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

// Walk the scope chain upward, returning a union of direct hits and
// using-directive hits at the first level that finds anything.
//
// C++ [basic.lookup.unqual]/2 + [namespace.udir]/2: an unqualified
// lookup that enters a scope S with using-directives produces the
// union of S's direct names and the names directly visible in each
// of S's using-directive targets. If any of those names exists, the
// search stops at this level; deeper enclosing scopes are not
// consulted ([basic.scope.scope]'s "first level with a match" rule).
//
// Resulting vector is materialised on demand because most calls hit
// only direct names and benefit from returning the per-scope storage
// pointer directly. When using-directives contribute, we allocate a
// fresh vector and return it via the static thread-local out-param;
// caller treats both shapes uniformly.
thread_local std::vector<Declaration*> tls_union;
const std::vector<Declaration*>* walk_chain(const Scope* from,
                                            std::string_view name) {
    for (const Scope* s = from; s != nullptr; s = s->parent) {
        const auto* direct = s->find_direct(name);
        if (s->using_directives.empty()) {
            if (direct) return direct;
            continue;
        }
        // Union: collect direct + each using-directive's direct.
        tls_union.clear();
        if (direct) {
            for (Declaration* d : *direct) tls_union.push_back(d);
        }
        for (const Scope* ud : s->using_directives) {
            if (!ud) continue;
            const auto* udh = ud->find_direct(name);
            if (!udh) continue;
            for (Declaration* d : *udh) {
                // Dedup against names already in the union — a name
                // that's both directly declared and pulled in by a
                // using-directive should appear once.
                bool dup = false;
                for (Declaration* e : tls_union) {
                    if (e == d) { dup = true; break; }
                }
                if (!dup) tls_union.push_back(d);
            }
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
    const auto* first = walk_chain(req.from_scope, req.path[0]);
    if (!first) return result;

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
        // Step further: must be a single, scope-introducing decl.
        if (hit->size() != 1 || !(*hit)[0]->introduced_scope) return {};
        current = (*hit)[0]->introduced_scope;
    }
    return result;
}
