#include "semantics/scope_builder.h"

#include "parser/ast.h"
#include "semantics/symbol_table.h"

namespace {

// Pull a NameRef-shaped name out of a declaration's name slot. Returns
// an empty string_view if the shape isn't what we expect — caller skips.
std::string_view name_of(const Node& n) {
    if (n.kind == NodeKind::NameRef) return n.text;
    return {};
}

void visit(SymbolTable& st, const Node& node, Scope* current);

void visit_children(SymbolTable& st, const Node& node, Scope* current) {
    for (const auto& c : node.children) {
        visit(st, *c, current);
    }
}

// FuncDef children = (ReturnType, Name, ParamList, [Block]).
// If `Name` is a `QualifiedName` this is an out-of-line definition —
// it doesn't add a fresh declaration to `parent`; it should bind to
// the in-class declaration (deferred). We still walk the body so any
// shape inside gets visited cleanly.
void register_func_def(SymbolTable& st, const Node& fd, Scope* parent) {
    if (fd.children.size() < 2) return;
    const Node& name_node = *fd.children[1];
    const std::string_view nm = name_of(name_node);
    if (nm.empty()) {
        // Out-of-line (QualifiedName) — skip declaration registration
        // but still process the body so locals don't leak.
        if (fd.children.size() >= 4
            && fd.children[3]->kind == NodeKind::Block) {
            visit_children(st, *fd.children[3], parent);
        }
        return;
    }

    Declaration* decl = st.make_declaration(nm, DeclKind::Function,
                                            parent, &fd);
    decl->location = fd.start_loc;

    Scope* func_scope = st.make_scope(ScopeKind::Function, parent, &fd);
    decl->introduced_scope = func_scope;
    st.bind_node_scope(&fd, func_scope);

    // Parameters live in the function scope.
    if (fd.children.size() >= 3 && fd.children[2]->kind == NodeKind::ParamList) {
        for (const auto& pd : fd.children[2]->children) {
            if (pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.size() < 2) continue;
            const std::string_view pn = name_of(*pd->children[1]);
            if (pn.empty()) continue;
            Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                 func_scope, pd.get());
            p->location = pd->start_loc;
        }
    }

    // Body block — recurse with a fresh Block scope under the function.
    if (fd.children.size() >= 4 && fd.children[3]->kind == NodeKind::Block) {
        const Node& body = *fd.children[3];
        Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
        st.bind_node_scope(&body, block_scope);
        visit_children(st, body, block_scope);
    }
}

// FuncDecl children = (ReturnType, Name, ParamList). No body — just
// register the declaration. Lookup uses this for forward declarations
// and method declarations inside a ClassBody.
void register_func_decl(SymbolTable& st, const Node& fd, Scope* parent) {
    if (fd.children.size() < 2) return;
    const std::string_view nm = name_of(*fd.children[1]);
    if (nm.empty()) return;
    Declaration* decl = st.make_declaration(nm, DeclKind::Function,
                                            parent, &fd);
    decl->location = fd.start_loc;
    // No body scope to bind — but a Function-shaped scope is useful as
    // an anchor for future param-lookup inside the declaration. Skip
    // it for now; the declaration itself is enough.
}

// Constructors and destructors. They're functions (kind=Function); the
// names are special — for ctor the NameRef is the class's own name,
// for dtor the dump renders as `~Class`. We use `name_of` on the
// inner NameRef when possible.
void register_ctor_or_dtor(SymbolTable& st, const Node& cd, Scope* parent,
                            bool is_dtor) {
    if (cd.children.empty()) return;
    const std::string_view nm = name_of(*cd.children[0]);
    if (nm.empty()) return;
    // Decorate dtor name with a leading '~' would require building a
    // string; we skip that and rely on the kind context. The name
    // string view points to the class identifier in source either way.
    Declaration* decl = st.make_declaration(nm, DeclKind::Function,
                                            parent, &cd);
    decl->location = cd.start_loc;
    // Function scope (for params, body) — only meaningful for defs.
    if (cd.kind == NodeKind::CtorDef || cd.kind == NodeKind::DtorDef) {
        Scope* func_scope = st.make_scope(ScopeKind::Function, parent, &cd);
        decl->introduced_scope = func_scope;
        st.bind_node_scope(&cd, func_scope);
        // ParamList for ctor lives in children[1]; for dtor there is
        // none (dtor takes no params).
        if (!is_dtor && cd.children.size() >= 2
            && cd.children[1]->kind == NodeKind::ParamList) {
            for (const auto& pd : cd.children[1]->children) {
                if (pd->kind != NodeKind::ParamDecl) continue;
                if (pd->children.size() < 2) continue;
                const std::string_view pn = name_of(*pd->children[1]);
                if (pn.empty()) continue;
                Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                     func_scope, pd.get());
                p->location = pd->start_loc;
            }
        }
        // Body block — last child.
        const Node& body = *cd.children.back();
        if (body.kind == NodeKind::Block) {
            Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
            st.bind_node_scope(&body, block_scope);
            visit_children(st, body, block_scope);
        }
    }
}

void register_struct_decl(SymbolTable& st, const Node& sd, Scope* parent) {
    if (sd.children.size() < 1) return;
    const std::string_view nm = name_of(*sd.children[0]);
    if (nm.empty()) return;

    Declaration* decl = st.make_declaration(nm, DeclKind::Type, parent, &sd);
    decl->location = sd.start_loc;
    // Create an empty Class scope as the introduced scope. Fields land in
    // it in a future step; today nothing queries it.
    Scope* class_scope = st.make_scope(ScopeKind::Class, parent, &sd);
    decl->introduced_scope = class_scope;
    st.bind_node_scope(&sd, class_scope);
    // Walk the ClassBody contents so member declarations land in the
    // class scope. ClassDecl children may be `(Name, ClassBody)` or
    // `(Name, BaseSpec, ClassBody)` — find the ClassBody rather than
    // assuming a fixed index.
    for (const auto& c : sd.children) {
        if (c->kind == NodeKind::ClassBody) {
            visit_children(st, *c, class_scope);
            break;
        }
    }
}

void register_namespace_decl(SymbolTable& st, const Node& nd, Scope* parent) {
    if (nd.children.size() < 2) return;
    const std::string_view nm = name_of(*nd.children[0]);
    if (nm.empty()) return;

    // C++ namespaces may be re-opened. If a Declaration of the same name
    // already exists in this scope and is a Namespace, re-use its body
    // scope. Otherwise create a fresh one.
    Scope* body_scope = nullptr;
    if (const auto* hit = parent->find_direct(nm)) {
        for (Declaration* d : *hit) {
            if (d->kind == DeclKind::Namespace && d->introduced_scope) {
                body_scope = d->introduced_scope;
                break;
            }
        }
    }

    Declaration* decl = st.make_declaration(nm, DeclKind::Namespace,
                                            parent, &nd);
    decl->location = nd.start_loc;

    if (!body_scope) {
        body_scope = st.make_scope(ScopeKind::Namespace, parent, &nd);
    }
    decl->introduced_scope = body_scope;
    st.bind_node_scope(&nd, body_scope);

    // Recurse into the NamespaceBody contents.
    if (nd.children[1]->kind == NodeKind::NamespaceBody) {
        visit_children(st, *nd.children[1], body_scope);
    }
}

// VarDecl children = (Type, Name) or (Type, Name, Init).
void register_var_decl(SymbolTable& st, const Node& vd, Scope* parent) {
    if (vd.children.size() < 2) return;
    const std::string_view nm = name_of(*vd.children[1]);
    if (nm.empty()) return;

    Declaration* decl = st.make_declaration(nm, DeclKind::Variable,
                                            parent, &vd);
    decl->location = vd.start_loc;
}

void visit(SymbolTable& st, const Node& node, Scope* current) {
    switch (node.kind) {
        case NodeKind::FuncDef:
            register_func_def(st, node, current);
            return;
        case NodeKind::FuncDecl:
            register_func_decl(st, node, current);
            return;
        case NodeKind::CtorDecl:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/false);
            return;
        case NodeKind::CtorDef:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/false);
            return;
        case NodeKind::DtorDecl:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/true);
            return;
        case NodeKind::DtorDef:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/true);
            return;
        case NodeKind::ClassDecl:
            register_struct_decl(st, node, current);
            return;
        case NodeKind::NamespaceDecl:
            register_namespace_decl(st, node, current);
            return;
        case NodeKind::VarDecl:
            register_var_decl(st, node, current);
            return;
        case NodeKind::Block: {
            // A free-standing block inside another block (e.g., compound
            // statement). Open a sub-scope for shadowing.
            Scope* sub = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, sub);
            visit_children(st, node, sub);
            return;
        }
        default:
            // Expression-level / control-flow nodes don't introduce
            // scopes (for-init, if-init, range-based-for live in step
            // 7+). Just walk through.
            visit_children(st, node, current);
            return;
    }
}

}  // namespace

void build_scopes(SymbolTable& st, const Node& root) {
    st.bind_node_scope(&root, &st.root());
    visit_children(st, root, &st.root());
}
