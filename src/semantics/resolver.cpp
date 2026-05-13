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

// Match the cast-vs-binop Ambiguous shape and pull out the shared inner
// name. Returns empty path if the shape doesn't match.
//
//   Ambiguous {
//     CastExpr(NAME, UnaryOp(op, ...)),       <- children[0]
//     BinaryOp(op, ParenExpr(NAME), ...)      <- children[1]
//   }
std::vector<std::string_view> ambig_inner_name(const Node& amb) {
    if (amb.children.size() != 2) return {};
    const Node& cast_alt = *amb.children[0];
    if (cast_alt.kind != NodeKind::CastExpr) return {};
    if (cast_alt.children.empty()) return {};
    return path_of(*cast_alt.children[0]);
}

void resolve_one(Node& amb, Scope* current, const SymbolTable& st) {
    auto path = ambig_inner_name(amb);
    if (path.empty()) return;  // unknown shape — leave alone

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);

    if (!res.found_any()) return;     // unresolved — lenient: keep Ambiguous
    if (res.is_ambiguous) return;     // truly ambiguous — same

    NodePtr chosen;
    if (res.is_type_only()) {
        chosen = std::move(amb.children[0]);   // cast alternative
    } else if (res.is_value_only()) {
        chosen = std::move(amb.children[1]);   // binary-op alternative
    } else {
        return;  // mixed (e.g., type + value or namespace) — bail
    }

    // Replace `amb` (which is the node we hold) with `chosen`'s contents.
    // We can't change `&amb`'s address, so we move chosen's payload onto
    // this node — preserving the parent's child slot.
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

}  // namespace

void resolve_ambiguous(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}
