#include "semantics/resolve_auto.h"

#include "parser/ast.h"
#include "semantics/deduce.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <utility>

namespace {

bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// `decltype(auto)` shape: DecltypeExpr whose single child is bare auto.
// Behaves like plain `auto` for deduction, except the inferred type
// replaces the whole DecltypeExpr — the user wanted "exactly what
// decltype(init) returns", which is what `infer_type` already
// produces. (Full reference-preservation per spec would also keep
// references when init is one; we accept the simplified form.)
bool is_decltype_auto(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        && n.children.size() == 1
        && is_auto_builtin(*n.children[0]);
}

// Detect whether `t` contains an `auto`-anchor — i.e. is either bare
// `BuiltinType auto`, `decltype(auto)`, or a chain of `ReferenceType`
// / `QualifiedType` wrappers ending in one of those. Enables resolving
// the qualifier variants (`auto&`, `const auto`, `const auto&`) and
// the C++14 `decltype(auto)` placeholder.
bool contains_auto_anchor(const Node& t) {
    if (is_auto_builtin(t)) return true;
    if (is_decltype_auto(t)) return true;
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType) {
        if (!t.children.empty()) {
            return contains_auto_anchor(*t.children[0]);
        }
    }
    return false;
}

// Replace the `BuiltinType auto` anchor inside a wrapper chain with
// `inferred`. The wrapper chain (`auto&`, `const auto`, `const auto&`)
// stays intact so the variable keeps the user-written
// reference / cv-qualifier shape. Returns true when a replacement
// happened. Caller handles the bare-auto case (no wrappers) by
// swapping `inferred` into the parent's slot directly.
bool splice_auto_anchor(Node& t, NodePtr inferred) {
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType) {
        if (t.children.empty()) return false;
        if (is_auto_builtin(*t.children[0])
            || is_decltype_auto(*t.children[0])) {
            t.children[0] = std::move(inferred);
            return true;
        }
        return splice_auto_anchor(*t.children[0], std::move(inferred));
    }
    return false;
}

// Walk into a function body for return statements that carry an
// expression. Function-try-block bodies aren't supported here yet.
// Returns up to `limit` return-operand pointers in source order.
void collect_returns(const Node& body, std::vector<const Node*>& out) {
    if (body.kind != NodeKind::Block) return;
    for (const auto& c : body.children) {
        if (c->kind == NodeKind::ReturnStmt && !c->children.empty()) {
            out.push_back(c->children[0].get());
        }
    }
}

void resolve_var_decl(Node& vd, SymbolTable& st, const Scope* scope) {
    if (vd.children.size() < 3) return;
    Node& type = *vd.children[0];
    if (!contains_auto_anchor(type)) return;
    const Node& init = *vd.children[2];
    NodePtr inferred = infer_type(init, st, scope);
    if (!inferred) return;
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        vd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
}

void resolve_func_def(Node& fd, SymbolTable& st, const Scope* outer_scope) {
    if (fd.children.size() < 4) return;
    Node& type = *fd.children[0];
    if (!contains_auto_anchor(type)) return;
    const Node& body = *fd.children[3];
    std::vector<const Node*> returns;
    collect_returns(body, returns);
    if (returns.empty()) return;
    const Scope* body_scope = st.scope_for(&body);
    if (!body_scope) body_scope = outer_scope;
    NodePtr inferred = infer_type(*returns.front(), st, body_scope);
    if (!inferred) return;
    // Consistency: every additional return statement must infer to a
    // structurally-equal type. If any disagrees we leave the auto
    // unresolved — that surfaces the conflict in downstream consumers
    // instead of silently picking the first one. The check uses the
    // existing `types_equal` machinery.
    for (std::size_t i = 1; i < returns.size(); ++i) {
        NodePtr other = infer_type(*returns[i], st, body_scope);
        if (!other) return;
        if (!types_equal(*inferred, *other)) return;
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        fd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
}

// Walk threads the enclosing scope down so VarDecls (which aren't
// scope-bound themselves) can look up names in their containing
// Block / FuncDef / NamespaceDecl scope. Whenever a node carries its
// own scope binding (Block, FuncDef body, ClassDecl, …), that scope
// becomes the enclosing scope for its children.
void walk(Node& n, SymbolTable& st, const Scope* current) {
    if (n.kind == NodeKind::VarDecl) {
        resolve_var_decl(n, st, current);
    } else if (n.kind == NodeKind::FuncDef) {
        resolve_func_def(n, st, current);
    }
    const Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, st, child_scope);
    }
}

}  // namespace

void resolve_auto_types(SymbolTable& st, Node& root) {
    walk(root, st, &st.root());
}
