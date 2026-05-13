#include "semantics/scope_builder.h"

#include "parser/ast.h"
#include "semantics/symbol_table.h"

#include <algorithm>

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

// Forward decl so register_template_decl can dispatch back into the
// general visitor for the wrapped declaration.
void visit(SymbolTable& st, const Node& node, Scope* current);

// TemplateDecl wraps a ClassDecl / FuncDef / FuncDecl. Build a
// TemplateParams scope between `parent` and the wrapped decl's
// introduced scope so lookups for `T` inside the body resolve to
// the template parameter declaration. The wrapped Declaration itself
// is still registered in `parent` (callers look it up by its plain
// name, not through the TemplateParams scope).
void register_template_decl(SymbolTable& st, const Node& td, Scope* parent) {
    if (td.children.size() < 2) return;

    // 1. TemplateParams scope, child of `parent`, holding the params.
    Scope* tparam_scope = st.make_scope(ScopeKind::TemplateParams, parent, &td);
    st.bind_node_scope(&td, tparam_scope);

    const Node& params = *td.children[0];
    if (params.kind == NodeKind::TemplateParamList) {
        for (const auto& p : params.children) {
            const Node* name_node = nullptr;
            if (p->kind == NodeKind::TemplateTypeParam) {
                if (!p->children.empty()) name_node = p->children[0].get();
            } else if (p->kind == NodeKind::TemplateNonTypeParam) {
                if (p->children.size() >= 2) name_node = p->children[1].get();
            }
            if (!name_node) continue;
            const std::string_view pn = name_of(*name_node);
            if (pn.empty()) continue;
            Declaration* pd = st.make_declaration(pn, DeclKind::TemplateParam,
                                                   tparam_scope, p.get());
            pd->location = p->start_loc;
            pd->is_dependent = true;
        }
    }

    // 2. Visit the wrapped declaration with `parent` so the inner
    //    declaration name lives in the outer scope.
    const Node& wrapped = *td.children[1];
    visit(st, wrapped, parent);

    // 3. Find the inner Declaration and splice the TemplateParams
    //    scope between it and the outer scope.
    std::string_view nm;
    switch (wrapped.kind) {
        case NodeKind::ClassDecl:
            if (!wrapped.children.empty()) nm = name_of(*wrapped.children[0]);
            break;
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            if (wrapped.children.size() >= 2) nm = name_of(*wrapped.children[1]);
            break;
        default:
            break;
    }
    if (nm.empty()) return;
    const auto* hit = parent->find_direct(nm);
    if (!hit || hit->empty()) return;
    Declaration* d = hit->back();
    d->is_template = true;
    if (d->introduced_scope) {
        Scope* inner = d->introduced_scope;
        if (inner->parent && inner->parent != tparam_scope) {
            auto& sib = inner->parent->children;
            sib.erase(std::remove(sib.begin(), sib.end(), inner), sib.end());
            inner->parent = tparam_scope;
            tparam_scope->children.push_back(inner);
        }
        // Point the Decl at the TemplateParams scope so dumps render
        // the params + inner scope as one nested group, and so a
        // qualified lookup like `Pair::first` walks through the
        // params on its way down to the class body.
        d->introduced_scope = tparam_scope;
    } else {
        // No introduced scope (e.g. FuncDecl forward declaration) —
        // still attach the TemplateParams scope so qualified lookup
        // and dumps work.
        d->introduced_scope = tparam_scope;
    }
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
        case NodeKind::OutOfLineDtorDef: {
            // Out-of-line dtor definition is the body of an already-
            // declared class member. We don't create a new declaration
            // here; just open a function/block scope so locals in the
            // body land in their own scope.
            Scope* func_scope = st.make_scope(ScopeKind::Function, current, &node);
            st.bind_node_scope(&node, func_scope);
            if (!node.children.empty()) {
                const Node& body = *node.children.back();
                if (body.kind == NodeKind::Block) {
                    Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
                    st.bind_node_scope(&body, block_scope);
                    visit_children(st, body, block_scope);
                }
            }
            return;
        }
        case NodeKind::ClassDecl:
            register_struct_decl(st, node, current);
            return;
        case NodeKind::NamespaceDecl:
            register_namespace_decl(st, node, current);
            return;
        case NodeKind::TemplateDecl:
            register_template_decl(st, node, current);
            return;
        case NodeKind::DeclModifierList:
            // Modifier-prefixed declaration: dispatch to the wrapped
            // decl. The modifier keywords themselves don't introduce
            // scopes or declarations.
            if (!node.children.empty()) {
                visit(st, *node.children.back(), current);
            }
            return;
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl: {
            // Type alias: register the alias name as a Type
            // declaration in the current scope. For TypedefDecl the
            // name is the second child; for UsingAliasDecl it's the
            // first.
            const Node* name_node = nullptr;
            if (node.kind == NodeKind::TypedefDecl && node.children.size() >= 2) {
                name_node = node.children[1].get();
            } else if (node.kind == NodeKind::UsingAliasDecl
                       && !node.children.empty()) {
                name_node = node.children[0].get();
            }
            if (!name_node) return;
            const std::string_view nm = name_of(*name_node);
            if (nm.empty()) return;
            Declaration* decl = st.make_declaration(nm, DeclKind::Type,
                                                    current, &node);
            decl->location = node.start_loc;
            return;
        }
        case NodeKind::EnumDecl: {
            // The enum type itself, if named, becomes a Type
            // declaration in the current scope. Enumerators live in
            // the enclosing scope for unscoped enums, and in a fresh
            // scope under the enum name for `enum class`.
            const Node* enum_name = nullptr;
            std::size_t first_enumerator = 0;
            if (!node.children.empty()
                && node.children[0]->kind == NodeKind::NameRef) {
                enum_name = node.children[0].get();
                first_enumerator = 1;
            }
            Scope* enumerator_scope = current;
            if (enum_name) {
                const std::string_view nm = name_of(*enum_name);
                if (!nm.empty()) {
                    Declaration* decl = st.make_declaration(nm, DeclKind::Type,
                                                            current, &node);
                    decl->location = node.start_loc;
                    if (node.keyword_id == KeywordId::Class) {
                        Scope* es = st.make_scope(ScopeKind::Class, current, &node);
                        decl->introduced_scope = es;
                        enumerator_scope = es;
                    }
                }
            }
            for (std::size_t k = first_enumerator; k < node.children.size(); ++k) {
                const Node& e = *node.children[k];
                if (e.kind != NodeKind::Enumerator || e.children.empty()) continue;
                const std::string_view en = name_of(*e.children[0]);
                if (en.empty()) continue;
                Declaration* d = st.make_declaration(en, DeclKind::Variable,
                                                     enumerator_scope, &e);
                d->location = e.start_loc;
            }
            return;
        }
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
        case NodeKind::RangeForStmt: {
            // Children = (Type, NameRef, range-Expr, body). The loop
            // variable lives in a fresh scope alongside the body.
            if (node.children.size() < 4) return;
            Scope* for_scope = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, for_scope);
            const std::string_view nm = name_of(*node.children[1]);
            if (!nm.empty()) {
                Declaration* d = st.make_declaration(nm, DeclKind::Variable,
                                                     for_scope, &node);
                d->location = node.children[1]->start_loc;
            }
            visit(st, *node.children[3], for_scope);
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

void register_declaration(SymbolTable& st, const Node& decl, Scope* parent) {
    visit(st, decl, parent);
}
