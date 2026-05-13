#pragma once

#include "semantics/declaration.h"
#include "semantics/scope.h"

#include <iosfwd>
#include <memory>
#include <unordered_map>
#include <vector>

// Owns the scope tree and every declaration. Constructed and populated by
// `ScopeBuilder`; consulted by `lookup()` and `Resolver`. Callers should
// not poke at the `scopes_` / `decls_` vectors directly — they exist for
// ownership, not as a public API.
class SymbolTable {
public:
    SymbolTable();

    Scope& root() { return *root_; }
    const Scope& root() const { return *root_; }

    // Used by the builder. The returned pointer stays valid for the
    // lifetime of the SymbolTable; we never resize-without-warning.
    Scope* make_scope(ScopeKind kind, Scope* parent, const Node* ast_node);
    Declaration* make_declaration(std::string_view name,
                                  DeclKind kind,
                                  Scope* owning_scope,
                                  const Node* ast_node);

    // Index that lets the resolver navigate "this scope-introducing AST
    // node corresponds to that Scope". Used to keep the resolver's
    // scope-stack walk fast (no AST search).
    void bind_node_scope(const Node* ast_node, Scope* scope);
    Scope* scope_for(const Node* ast_node) const;

    // Pretty-print the scope tree as an indented S-expression — used by
    // `--dump-symbols` golden tests.
    void dump(std::ostream& out) const;

private:
    std::vector<std::unique_ptr<Scope>> scopes_;
    std::vector<std::unique_ptr<Declaration>> decls_;
    Scope* root_ = nullptr;
    std::unordered_map<const Node*, Scope*> node_to_scope_;
};
