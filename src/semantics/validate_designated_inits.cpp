#include "semantics/validate_designated_inits.h"

#include "diagnostics/diagnostics.h"
#include "semantics/ast_helpers.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <string>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// Resolve a type AST (NameRef or QualifiedName) to a class Declaration
// in `from`'s scope chain. Returns nullptr for non-class types,
// unresolvable names, or ambiguous lookups (dependent contexts get
// the same nullptr treatment — caller skips validation silently).
const Declaration* resolve_class_type(const Node& type_node, Scope* from,
                                       const SymbolTable& st) {
    std::vector<std::string_view> path;
    if (type_node.kind == NodeKind::NameRef) {
        if (type_node.text.empty()) return nullptr;
        path.push_back(type_node.text);
    } else if (type_node.kind == NodeKind::QualifiedName) {
        for (const auto& c : type_node.children) {
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type
            && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl) {
            return d;
        }
    }
    return nullptr;
}

// Does the `ClassBody` declare a data member `name`, one of an anonymous union
// or struct in it included ([class.union.anon]/1: its members are named as if
// they were the enclosing class's)?
bool body_declares_field(const Node& body, std::string_view name) {
    for (const auto& m : body.children) {
        if (!m) continue;
        if (ast_helpers::is_anonymous_member(*m)) {
            for (const auto& c : m->children)
                if (c && c->kind == NodeKind::ClassBody && body_declares_field(*c, name)) return true;
            continue;
        }
        // #785 — a `mutable` / `alignas` member is wrapped; a static one is
        // no element.
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->children.size() < 2 || !c->children[1]) continue;
        if (c->children[1]->kind == NodeKind::NameRef && c->children[1]->text == name) return true;
    }
    return false;
}

bool declares_field(const Declaration& class_decl, std::string_view name) {
    if (!class_decl.ast_node || class_decl.ast_node->kind != NodeKind::ClassDecl) return false;
    for (const auto& c : class_decl.ast_node->children)
        if (c && c->kind == NodeKind::ClassBody) return body_declares_field(*c, name);
    return false;
}

void validate_init_list(const Node& init_list, const Node& target_type,
                         Scope* scope, const SymbolTable& st,
                         Diagnostics& diag) {
    // Only do work when at least one designator is actually present.
    // Positional InitLists are valid against any aggregate; no per-
    // field check applies here.
    bool has_designator = false;
    for (const auto& c : init_list.children) {
        if (c && c->kind == NodeKind::DesignatedInit) {
            has_designator = true;
            break;
        }
    }
    if (!has_designator) return;

    const Declaration* class_decl = resolve_class_type(target_type, scope, st);
    if (!class_decl) {
        // Type unresolvable — could be a dependent template type, a
        // typedef'd alias we don't trace through, or simply an error
        // already reported elsewhere. Either way, silence is safer than
        // a false positive.
        return;
    }

    // Only the "name must exist" check survives here. The standard
    // ([dcl.init.aggr]/3.5) requires designators to appear in
    // declaration order in C++, but cpplet's IR lowering pass already
    // re-orders by name when assembling the `Construct` node, so the
    // strict-order rule has no semantic effect downstream. Many C
    // headers and cppreference C-style examples spell designators in
    // arbitrary order; rejecting them is needless friction. The C
    // standard ([6.7.10]) and gcc/clang in `-fpermissive` mode accept
    // arbitrary order, and so do we.
    for (const auto& c : init_list.children) {
        if (!c || c->kind != NodeKind::DesignatedInit) continue;
        if (c->children.empty()) continue;
        const Node& nm = *c->children[0];
        if (nm.kind != NodeKind::NameRef) continue;
        if (!declares_field(*class_decl, nm.text)) {
            diag.error(loc_of(nm),
                "no member named '" + std::string(nm.text)
                + "' in '" + std::string(class_decl->name) + "'");
        }
    }
}

void walk(Node& n, Scope* current, SymbolTable& st, Diagnostics& diag) {
    // Var-decl initialisers carry the canonical "target type" — its
    // declared type sits in children[0], the InitList (if any) in
    // children[2]. Other DesignatedInit positions (function arg, array
    // element, nested init) need overload resolution / a more
    // sophisticated walk to know their target type; deferred.
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3) {
        const Node& type_n = *n.children[0];
        const Node& init = *n.children[2];
        if (init.kind == NodeKind::InitList) {
            validate_init_list(init, type_n, current, st, diag);
        }
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, st, diag);
    }
}

}  // namespace

void validate_designated_inits(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), st, diag);
}
