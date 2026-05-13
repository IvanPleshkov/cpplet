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

// Walk the scope chain upward, returning the first non-empty match for
// `name`. Direct-only for now; using-directives are a placeholder.
const std::vector<Declaration*>* walk_chain(const Scope* from,
                                            std::string_view name) {
    for (const Scope* s = from; s != nullptr; s = s->parent) {
        if (const auto* hit = s->find_direct(name)) {
            return hit;
        }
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
