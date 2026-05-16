#include "semantics/resolver.h"

#include "parser/ast.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace {

// Extract the path (single name or qualified parts) from a leaf that may
// be either a NameRef or a QualifiedName. Returns empty if neither.
std::vector<std::string_view> path_of(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        return {n.text};
    }
    if (n.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(n.children.size());
        for (const auto& c : n.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    return {};
}

// Replace `amb`'s payload with the chosen alternative's payload,
// preserving the parent's child slot identity.
void collapse_to(Node& amb, NodePtr chosen) {
    Node& src = *chosen;
    amb.kind = src.kind;
    amb.keyword_id = src.keyword_id;
    amb.punct_id = src.punct_id;
    amb.text = src.text;
    amb.int_value = src.int_value;
    amb.start_loc = src.start_loc;
    amb.end_loc = src.end_loc;
    amb.children = std::move(src.children);
}

// Match the cast-vs-binop Ambiguous shape and pull out the shared
// inner name. Returns empty path if the shape doesn't match.
//
//   Ambiguous {
//     CastExpr(NAME, UnaryOp(op, ...)),       <- children[0]
//     BinaryOp(op, ParenExpr(NAME), ...)      <- children[1]
//   }
std::vector<std::string_view> cast_ambig_inner_name(const Node& amb) {
    if (amb.children.size() != 2) return {};
    const Node& cast_alt = *amb.children[0];
    if (cast_alt.kind != NodeKind::CastExpr) return {};
    if (cast_alt.children.empty()) return {};
    return path_of(*cast_alt.children[0]);
}

// Match the template-id-vs-comparison Ambiguous shape and pull out the
// template-name path.
//
//   Ambiguous {
//     CallExpr(TemplateId(NAME, …), ArgList(…)),    <- children[0]
//     BinaryOp(>, BinaryOp(<, NAME, …), …)           <- children[1]
//   }
std::vector<std::string_view> template_ambig_name(const Node& amb) {
    if (amb.children.size() != 2) return {};
    const Node& call_alt = *amb.children[0];
    if (call_alt.kind != NodeKind::CallExpr) return {};
    if (call_alt.children.empty()) return {};
    const Node& tid = *call_alt.children[0];
    if (tid.kind != NodeKind::TemplateId) return {};
    if (tid.children.empty()) return {};
    return path_of(*tid.children[0]);
}

bool try_resolve_cast_ambig(Node& amb, Scope* current,
                             const SymbolTable& st) {
    auto path = cast_ambig_inner_name(amb);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);

    if (!res.found_any() || res.is_ambiguous) return true;  // shape matched

    NodePtr chosen;
    if (res.is_type_only()) {
        chosen = std::move(amb.children[0]);
    } else if (res.is_value_only()) {
        chosen = std::move(amb.children[1]);
    } else {
        return true;
    }
    collapse_to(amb, std::move(chosen));
    return true;
}

bool try_resolve_template_ambig(Node& amb, Scope* current,
                                 const SymbolTable& st) {
    auto path = template_ambig_name(amb);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);

    if (!res.found_any() || res.is_ambiguous) return true;

    bool any_template = false;
    for (const Declaration* d : res.candidates) {
        if (d->is_template) { any_template = true; break; }
    }

    NodePtr chosen;
    if (any_template) {
        chosen = std::move(amb.children[0]);   // template-call
    } else {
        chosen = std::move(amb.children[1]);   // binary-op chain
    }
    collapse_to(amb, std::move(chosen));
    return true;
}

void resolve_one(Node& amb, Scope* current, const SymbolTable& st) {
    if (try_resolve_cast_ambig(amb, current, st)) return;
    if (try_resolve_template_ambig(amb, current, st)) return;
    // Unknown Ambiguous shape — leave alone.
}

void walk(SymbolTable& st, Node& node, Scope* current) {
    // Update the scope cursor when entering a scope-introducing node.
    Scope* here = current;
    Scope* maybe = st.scope_for(&node);
    if (maybe) here = maybe;

    if (node.kind == NodeKind::Ambiguous) {
        resolve_one(node, here, st);
        // After resolution, `node` may now be e.g. a BinaryOp containing
        // children that themselves want walking. Re-dispatch.
        if (node.kind != NodeKind::Ambiguous) {
            walk(st, node, here);
            return;
        }
    }

    for (auto& c : node.children) {
        walk(st, *c, here);
    }
}

// Returns true when `(parent, idx)` is the slot that *introduces* the
// declaration's name (and isn't a use of an already-declared name).
// We skip phase-1 binding on those NameRefs because the binding would
// just point the name back at its own Declaration, which adds no
// information and only pollutes diagnostic dumps with `-> self`
// annotations.
bool is_defining_name_slot(NodeKind parent_kind, std::size_t idx) {
    switch (parent_kind) {
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            return idx == 1;
        case NodeKind::ClassDecl:
        case NodeKind::CtorDef:
        case NodeKind::CtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::ConceptDecl:
        case NodeKind::EnumDecl:
        case NodeKind::Enumerator:
        case NodeKind::NamespaceDecl:
        case NodeKind::TemplateTypeParam:
            return idx == 0;
        case NodeKind::VarDecl:
        case NodeKind::ParamDecl:
        case NodeKind::TemplateNonTypeParam:
            return idx == 1;
        // LabelStmt's first child is a label-name, never a use.
        case NodeKind::LabelStmt:
        case NodeKind::GotoStmt:
            // GotoStmt's target is also a label, looked up via a label
            // table — not the ordinary name lookup.
            return idx == 0;
        default:
            return false;
    }
}

// Walk the AST setting `is_dependent` on NameRefs whose lookup
// finds a TemplateParam Declaration. Also captures **phase-1
// bindings** on the NameRef itself: when ordinary lookup at the
// definition's scope yields a single non-dependent Declaration,
// store it on `Node::resolved_decl`. That binding is the C++
// standard's "name was looked up at template definition" and stays
// stable across substitution (deep_copy preserves it).
//
// `parent_kind` / `index_in_parent` carry the AST context so the
// walker can skip NameRefs that introduce a declaration (FuncDef's
// name slot, etc.) — those are not name uses and binding them
// just produces self-references.
//
// Tracks the scope cursor the same way `walk` does. Operates after
// `resolve_ambiguous` so the tree shape is stable.
void mark_walk(SymbolTable& st, Node& node, Scope* current,
               NodeKind parent_kind, std::size_t index_in_parent) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    const bool defining = is_defining_name_slot(parent_kind, index_in_parent);
    if (node.kind == NodeKind::NameRef && !node.resolved_decl) {
        LookupRequest req;
        req.path = {node.text};
        req.from_scope = here;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous) {
            // Dependent flag: every candidate must be dependent for
            // the NameRef to be classified dependent. A mixed set
            // means the call site picks via other context and the
            // dependent half doesn't dictate. We set this even for
            // declaration-name positions (e.g. the `T` in
            // `template<typename T>`) — `T` IS dependent there.
            bool all_dep = true;
            for (const Declaration* d : res.candidates) {
                if (!d->is_dependent) { all_dep = false; break; }
            }
            if (all_dep) {
                node.is_dependent = true;
            } else if (res.candidates.size() == 1 && !defining) {
                // Phase-1 binding: a single, non-dependent candidate
                // is stable — record it. Overload sets are left
                // unbound so the picker can narrow at the call site
                // (and ADL can extend the candidate list with
                // argument-dependent finds). Defining-name positions
                // (FuncDef's name slot etc.) are skipped — they
                // introduce the Declaration rather than refer to it.
                const Declaration* d = res.candidates.front();
                if (!d->is_dependent) {
                    node.resolved_decl = d;
                }
            }
        }
    } else if (node.kind == NodeKind::QualifiedName && !node.resolved_decl
               && node.children.size() >= 2) {
        // Multi-component lookup for `A::B::…` when the leading
        // component is concrete. Post-substitute this also handles
        // `T::value_type` after the template-param T was replaced by
        // a concrete class — the alias / member resolves to a stable
        // Declaration that lower_type / the picker can consume.
        // Skip when any component is dependent (the whole name is
        // dependent and only phase-2 / instance-time substitution
        // can pin it down) or non-NameRef-shaped (template-id
        // components live under a richer rule and the multi-step
        // walk_chain doesn't model them).
        LookupRequest req;
        req.path.reserve(node.children.size());
        bool ok = true;
        for (const auto& c : node.children) {
            if (!c || c->kind != NodeKind::NameRef
                || c->is_dependent) { ok = false; break; }
            req.path.push_back(c->text);
        }
        if (ok) {
            req.from_scope = here;
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            if (res.found_any() && !res.is_ambiguous
                && res.candidates.size() == 1) {
                node.resolved_decl = res.candidates.front();
            }
        }
    }

    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (node.children[i]) {
            mark_walk(st, *node.children[i], here, node.kind, i);
        }
    }
}

}  // namespace

void resolve_ambiguous(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}

void mark_dependent_names(SymbolTable& st, Node& root) {
    mark_walk(st, root, &st.root(), NodeKind::Root, 0);
}
