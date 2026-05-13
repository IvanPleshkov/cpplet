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

// Walk the AST setting `is_dependent` on NameRefs whose lookup
// finds a TemplateParam Declaration. Tracks the scope cursor the
// same way `walk` does. Operates after `resolve_ambiguous` so the
// tree shape is stable.
void mark_walk(SymbolTable& st, Node& node, Scope* current) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    if (node.kind == NodeKind::NameRef) {
        LookupRequest req;
        req.path = {node.text};
        req.from_scope = here;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous) {
            // All-or-nothing: mark only when every candidate is
            // dependent. A mixed set means the call site picks via
            // other context and the dependent half doesn't dictate.
            bool all_dep = true;
            for (const Declaration* d : res.candidates) {
                if (!d->is_dependent) { all_dep = false; break; }
            }
            if (all_dep) node.is_dependent = true;
        }
    }

    for (auto& c : node.children) {
        mark_walk(st, *c, here);
    }
}

}  // namespace

void resolve_ambiguous(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}

void mark_dependent_names(SymbolTable& st, Node& root) {
    mark_walk(st, root, &st.root());
}
