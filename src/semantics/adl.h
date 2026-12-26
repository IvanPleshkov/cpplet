#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

class InstanceRegistry;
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
// Hidden-friend ADL: associated classes contribute the inline-defined
// friend functions on their `Declaration::hidden_friends` list. These
// friends are intentionally unreachable from ordinary lookup (they
// don't appear in any Scope's `by_name`) and only the ADL walk finds
// them.

// Result of the associated-set computation: namespaces walk via
// `by_name`, classes contribute their `hidden_friends` via the second
// vector. Order in either vector is stable but not semantically
// meaningful — the caller flattens both lists into the ADL candidate
// set.
struct AdlAssociated {
    std::vector<Scope*> namespaces;
    std::vector<const Declaration*> classes;
};

// Compute the associated-namespace + associated-class set for a list
// of argument expressions.
// `registry` is optional but load-bearing for arguments whose type
// only the instance registry can name — a member call on a
// class-template INSTANCE (`r.begin()`), whose receiver class is found
// by the structural registry match inside `infer_type`. Without it the
// argument types come back null, the associated set is empty, and a
// hidden friend (`friend bool operator==(const iterator&, const
// iterator&) = default;`) is unreachable (#971).
AdlAssociated associated_entities(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope,
    const InstanceRegistry* registry = nullptr);

// Is `t`, behind its references and pointers, a member of a class template
// specialisation or an alias template: `add_rvalue_reference<S&>::type`? The
// target of such an alias names the parameters, not the arguments.
bool names_alias_with_arguments(const Node& t);

// Legacy entry point — returns only the namespace half. Kept for
// callers that don't (yet) consume the class half.
std::vector<Scope*> associated_namespaces(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope);

// Look up `name` directly in each of `namespaces`, plus each
// associated class's `hidden_friends` list. Returns a flat
// (deduplicated by `ast_node`) vector of Declarations. Only
// `DeclKind::Function` results are returned — ADL never finds types,
// variables, or namespaces.
// `asker` is the scope of the call: a function that only another
// translation unit declares is not found, unless the call is in a
// specialization that several units may share. `unit` is the one the call
// was written in, for a scope that no single unit has.
std::vector<const Declaration*> adl_lookup_functions(
    std::string_view name,
    const std::vector<Scope*>& namespaces,
    const std::vector<const Declaration*>& associated_classes,
    const Scope* asker, std::uint32_t unit = 0);
