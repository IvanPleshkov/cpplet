#include "semantics/resolve_auto.h"

#include "parser/ast.h"
#include "semantics/deduce.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace {

bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// Walk into a function body for the first return-statement that
// carries an expression. Function-try-block bodies aren't yet
// supported here — they'd need to dive into the try's body block.
const Node* first_return_with_expr(const Node& body) {
    if (body.kind != NodeKind::Block) return nullptr;
    for (const auto& c : body.children) {
        if (c->kind == NodeKind::ReturnStmt && !c->children.empty()) {
            return c->children[0].get();
        }
    }
    return nullptr;
}

void resolve_var_decl(Node& vd, SymbolTable& st, const Scope* scope) {
    if (vd.children.size() < 3) return;
    if (!is_auto_builtin(*vd.children[0])) return;
    const Node& init = *vd.children[2];
    NodePtr inferred = infer_type(init, st, scope);
    if (!inferred) return;
    vd.children[0] = std::move(inferred);
}

void resolve_func_def(Node& fd, SymbolTable& st, const Scope* outer_scope) {
    if (fd.children.size() < 4) return;
    if (!is_auto_builtin(*fd.children[0])) return;
    const Node& body = *fd.children[3];
    const Node* ret_expr = first_return_with_expr(body);
    if (!ret_expr) return;
    // Inference runs in the function body's scope so parameters and
    // locals resolve correctly.
    const Scope* body_scope = st.scope_for(&body);
    if (!body_scope) body_scope = outer_scope;
    NodePtr inferred = infer_type(*ret_expr, st, body_scope);
    if (!inferred) return;
    fd.children[0] = std::move(inferred);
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
