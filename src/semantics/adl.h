#pragma once

#include <string_view>
#include <vector>

class SymbolTable;
struct Declaration;
struct Node;
struct Scope;

// Argument-dependent lookup (Koenig lookup) helpers.
//
// Standard ADL [basic.lookup.argdep]: for an unqualified function call
// `f(args)` or operator expression `a + b`, the candidate set is the
// union of the names found by ordinary lookup AND by lookup in the
// "associated namespaces" of each argument's type. The same applies
// to operator overload selection.
//
// What this implementation does:
//   - Inspects each argument's inferred type.
//   - For class / class-template / qualified-class types, finds the
//     enclosing namespace of the type's Declaration and adds it to
//     the associated set.
//   - Recurses through pointer / reference / cv-qualified wrappers so
//     `T*`, `T&`, `const T` produce the same associated set as `T`.
//   - Walks the transitive base-class chain (via Declaration::bases)
//     so `Derived` argument pulls in `Base`'s enclosing namespace too.
//   - For `Container<T>` style TemplateId leaves, recurses through
//     each type argument so `vector<MyT>` pulls in MyT's namespace.
//
// What it intentionally does NOT do (yet):
//   - Associated CLASSES proper (the "hidden friend" idiom — friend
//     functions declared inside a class are found only via ADL on
//     that class). Needs friend-declaration modelling, which today
//     just stores the `friend` keyword as a decl modifier.

// Compute the associated-namespace set for a list of argument
// expressions. Returns a (deduplicated) vector of Namespace / Global
// scopes. Order is stable but not semantically meaningful.
std::vector<Scope*> associated_namespaces(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope);

// Look up `name` directly in each of `namespaces`. Returns a flat
// (deduplicated by `ast_node`) vector of Declarations. Only
// `DeclKind::Function` results are returned — ADL never finds types,
// variables, or namespaces.
std::vector<const Declaration*> adl_lookup_functions(
    std::string_view name,
    const std::vector<Scope*>& namespaces);
