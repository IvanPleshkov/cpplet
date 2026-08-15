#include "semantics/validate_subscript_arity.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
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

const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

const Node* peel_cv(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type;
}

// The WRITTEN type slot of a variable or parameter declaration; null for
// anything else (functions, types, structured bindings, …). No alias is
// followed — `using A = int[3]; A a;` deliberately yields a NameRef and
// therefore no diagnostic.
const Node* declared_type_of(const Declaration& d) {
    const Node* a = d.ast_node;
    if (!a) return nullptr;
    if (a->kind != NodeKind::VarDecl && a->kind != NodeKind::ParamDecl) {
        return nullptr;
    }
    return child_at(*a, 0);
}

// `base` is a bare identifier that ordinary lookup pins to exactly one
// non-dependent object whose declared type is spelled as an array.
// An overload set, an ambiguity or any non-array type means "not pinned
// down" and the caller stays quiet.
bool names_builtin_array(SymbolTable& st, const Node& base, Scope* from) {
    if (base.kind != NodeKind::NameRef || base.text.empty()) return false;
    LookupRequest req;
    req.path.push_back(base.text);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return false;
    const Declaration* d = res.candidates[0];
    if (!d || d->kind != DeclKind::Variable || d->is_dependent) return false;
    const Node* t = peel_cv(declared_type_of(*d));
    return t && t->kind == NodeKind::ArrayType;
}

void walk(Node& n, Scope* current, SymbolTable& st, Diagnostics& diag) {
    // SubscriptExpr children are `callee, index…` — two or more indices
    // is the P2128 argument-separator shape.
    if (n.kind == NodeKind::SubscriptExpr && n.children.size() >= 3) {
        const Node* base = n.children[0].get();
        if (base && names_builtin_array(st, *base, current)) {
            diag.error(loc_of(n),
                "built-in array subscript takes exactly one index, but "
                + std::to_string(n.children.size() - 1)
                + " were given (since C++23 the ',' inside '[]' separates "
                  "arguments, it is not a comma expression)");
        }
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, st, diag);
    }
}

}  // namespace

void validate_subscript_arity(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), st, diag);
}
