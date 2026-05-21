#include "semantics/lookup.h"

#include "parser/ast.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace {

bool is_type_decl(const Declaration& d) {
    return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias;
}

// Spell a type-shape node as its canonical string representation
// (`allocator_traits<allocator<int>>`) — used to look up the
// instance Declaration when chasing a using-alias.
bool spell_type_canonical(const Node& n, std::string& out) {
    switch (n.kind) {
        case NodeKind::NameRef:
            out.append(n.text.data(), n.text.size());
            return true;
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                if (!n.children[i]
                    || !spell_type_canonical(*n.children[i], out)) return false;
                if (i + 1 < n.children.size()) out += "::";
            }
            return true;
        case NodeKind::TemplateId: {
            if (n.children.empty()
                || !spell_type_canonical(*n.children[0], out)) return false;
            out += '<';
            if (n.children.size() >= 2) {
                const Node& args = *n.children[1];
                for (std::size_t i = 0; i < args.children.size(); ++i) {
                    if (i) out += ", ";
                    if (!args.children[i]
                        || !spell_type_canonical(*args.children[i], out)) return false;
                }
            }
            out += '>';
            return true;
        }
        case NodeKind::BuiltinType:
            switch (n.keyword_id) {
                case KeywordId::Void:    out += "void";   return true;
                case KeywordId::Bool:    out += "bool";   return true;
                case KeywordId::Int:     out += "int";    return true;
                case KeywordId::Char:    out += "char";   return true;
                case KeywordId::Float:   out += "float";  return true;
                case KeywordId::Double:  out += "double"; return true;
                case KeywordId::Long:    out += "long";   return true;
                case KeywordId::Short:   out += "short";  return true;
                default: return false;
            }
        default:
            return false;
    }
}

// Forward decl — `alias_target_scope` falls back to walk_chain when
// the resolver didn't pin the alias body's class-template head.
const std::vector<Declaration*>* walk_chain(const Scope* from,
                                             std::string_view name,
                                             bool& ambiguous_out);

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
Scope* alias_target_scope(const Declaration* d) {
    if (!d || !d->ast_node) return nullptr;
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
                const auto* first = walk_chain(
                    d->owning_scope, path[0], ambiguous_dummy);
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
    if (target->kind == NodeKind::TemplateId && tgt_decl->owning_scope) {
        const Node& head = *target->children[0];
        const Node* leaf = &head;
        if (head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            leaf = head.children.back().get();
        }
        std::string canonical;
        if (leaf && spell_type_canonical(*leaf, canonical)) {
            canonical += '<';
            bool ok = true;
            if (target->children.size() >= 2) {
                const Node& args = *target->children[1];
                for (std::size_t i = 0; i < args.children.size(); ++i) {
                    if (i) canonical += ", ";
                    if (!args.children[i]
                        || !spell_type_canonical(*args.children[i],
                                                  canonical)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                canonical += '>';
                if (const auto* bucket =
                        tgt_decl->owning_scope->find_direct(canonical)) {
                    for (Declaration* inst : *bucket) {
                        if (inst && inst->introduced_scope) {
                            Scope* s = inst->introduced_scope;
                            // Walk down through TemplateParams to
                            // the class body so member lookup hits
                            // the declared methods. Instance decls
                            // may carry the TemplateParams wrapper
                            // as `introduced_scope` mirroring primary
                            // templates.
                            if (s->kind == ScopeKind::TemplateParams) {
                                for (Scope* c : s->children) {
                                    if (c && c->kind == ScopeKind::Class) {
                                        s = c;
                                        break;
                                    }
                                }
                            }
                            return s;
                        }
                    }
                }
            }
        }
    }
    return tgt_decl->introduced_scope;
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
    // which is a step-7 problem. Forward + body class declarations get
    // separate empty / full class scopes; prefer the non-empty one. See
    // the matching note at the second-loop entry below.
    const Scope* current = nullptr;
    bool first_conflict = false;
    for (const Declaration* d : *first) {
        Scope* d_scope = d->introduced_scope;
        if (!d_scope) d_scope = alias_target_scope(d);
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
            if (!d_scope) d_scope = alias_target_scope(d);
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
