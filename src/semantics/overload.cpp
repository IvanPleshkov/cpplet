#include "semantics/overload.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <unordered_set>
#include <vector>

namespace {

// Pull the lookup-path out of a CallExpr's callee, returning empty if
// it's a shape we don't (yet) resolve overloads on — TemplateId,
// MemberAccess, ParenExpr-of-NameRef, etc.
std::vector<std::string_view> callee_path(const Node& callee) {
    if (callee.kind == NodeKind::NameRef) {
        return {callee.text};
    }
    if (callee.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(callee.children.size());
        for (const auto& c : callee.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    return {};
}

// Count actual `ParamDecl`s in a function declaration. The
// declaration's AST shape for FuncDef / FuncDecl is
// `(ReturnType, Name, ParamList, …)`, so the third child holds the
// param list.
int param_count(const Declaration& decl) {
    if (!decl.ast_node) return -1;
    const Node& d = *decl.ast_node;
    if (d.kind != NodeKind::FuncDef && d.kind != NodeKind::FuncDecl) return -1;
    if (d.children.size() < 3) return -1;
    const Node& pl = *d.children[2];
    if (pl.kind != NodeKind::ParamList) return -1;
    int count = 0;
    for (const auto& c : pl.children) {
        if (c->kind == NodeKind::ParamDecl) ++count;
    }
    return count;
}

void resolve_callee(SymbolTable& st, Node& callee, Scope* scope, int n_args) {
    auto path = callee_path(callee);
    if (path.empty()) return;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;

    // Filter to functions and deduplicate by ast_node so an instance
    // and its shadow bare-name Decl (slice-4 register_declaration
    // creates both) don't double-up the overload set.
    std::vector<const Declaration*> functions;
    std::unordered_set<const Node*> seen_nodes;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen_nodes.insert(d->ast_node).second) continue;
        functions.push_back(d);
    }
    if (functions.empty()) return;

    // Match by arg count, then partition into user-written
    // (concrete) and specialization (auto-generated). `is_template`
    // placeholders never get picked — they have to be instantiated
    // first (via slice 4 explicit `<args>` or slice 7 deduction),
    // and the resulting instance enters the candidate set as a
    // specialization.
    std::vector<const Declaration*> user_written;
    std::vector<const Declaration*> specializations;
    for (const Declaration* d : functions) {
        if (param_count(*d) != n_args) continue;
        if (d->is_template) continue;
        if (d->is_specialization) specializations.push_back(d);
        else user_written.push_back(d);
    }
    if (user_written.size() == 1) {
        callee.resolved_decl = user_written.front();
        return;
    }
    if (user_written.empty() && specializations.size() == 1) {
        callee.resolved_decl = specializations.front();
        return;
    }
    // Still tied or none — leave resolved_decl = nullptr.
}

void walk(SymbolTable& st, Node& node, Scope* current) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2) {
        Node& callee = *node.children[0];
        int n_args = 0;
        const Node& args = *node.children[1];
        if (args.kind == NodeKind::ArgList) {
            n_args = static_cast<int>(args.children.size());
        }
        resolve_callee(st, callee, here, n_args);
    }

    for (auto& c : node.children) {
        walk(st, *c, here);
    }
}

}  // namespace

void resolve_overloads(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}
