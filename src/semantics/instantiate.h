#pragma once

#include "parser/ast.h"

#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class SymbolTable;
class Diagnostics;
struct Declaration;

// One materialised template instance. Holds the substituted AST
// regardless of whether substitution succeeded — failed instances are
// kept so their ill-formed shape can be inspected in dumps and
// diagnostics, but they aren't registered in the symbol table and the
// recursive instantiation scan skips them.
struct Instance {
    // Mangled canonical name, e.g. `identity<int>` or `Box<Box<int>>`.
    // Owned by the registry; references in declarations point into
    // this string.
    std::string name;
    // The substituted AST subtree (FuncDef / ClassDecl / FuncDecl).
    NodePtr tree;
    // The Declaration the instantiator added to the symbol table.
    // Null when `pruned` is true.
    Declaration* decl = nullptr;
    // Depth at which this instance was created. Top-level requests are
    // depth 1.
    int depth = 0;
    // Slice 6: true when SFINAE pruned this candidate. The instance
    // stays in the registry for visibility but doesn't participate in
    // lookup or further instantiation.
    bool pruned = false;
};

// Append-only store of all instantiated templates, keyed by canonical
// spelling. Holds the substituted AST trees so their NameRef::text
// views (and the Instance's `name`) stay valid for the lifetime of
// the compilation unit.
class InstanceRegistry {
public:
    // Returns nullptr if no instance with this canonical name exists.
    const Instance* find(std::string_view canonical_name) const;

    // Add a new instance. Caller-supplied `name` is moved into the
    // entry; `tree` ownership transfers in. Returns a stable pointer
    // to the registered Instance.
    Instance* add(std::string name, NodePtr tree, int depth);

    const std::vector<std::unique_ptr<Instance>>& entries() const {
        return entries_;
    }

private:
    std::vector<std::unique_ptr<Instance>> entries_;
    std::unordered_map<std::string_view, Instance*> by_name_;
};

// Drive instantiation across an entire (resolved + dependent-name-
// marked) AST. Walks `root`, finds every `TemplateId` whose head
// resolves to a `is_template` Declaration, queues an instantiation
// request, and processes the queue until exhaustion or until
// `max_depth` is exceeded. Each completed instance is added to
// `registry` and the symbol table.
//
// Skips TemplateIds whose arguments contain `is_dependent` nodes —
// those are nested instantiations inside an outer template body and
// will be picked up after the outer is itself instantiated.
//
// Returns the number of instances created. Depth-limit overflows
// emit a diagnostic and don't expand the offending request.
int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth = 1024);

// Pretty-print the registry: `== Instance: <name> ==` for successful
// instances, then `== Pruned: <name> ==` blocks for those rejected
// by SFINAE-shape detection. The pruned trees ARE printed so the
// reader can see why substitution failed.
void print_instances(const InstanceRegistry& registry, std::ostream& out);
