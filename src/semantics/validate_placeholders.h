#pragma once

#include <string>

struct Node;
struct Scope;
class Diagnostics;
class InstanceRegistry;
class SymbolTable;

// Code outside of templates, once every `auto` that can be deduced is:
// - `auto* p = 1;`, `auto* f() { return 1; }`: a pattern with a `*` for a type that is no pointer
//   (`pointer_placeholder_refuses`, resolve_auto.h), or for a function without a value;
// - `int& f() { return g(); }`, `auto& f() { return g(); }`: an lvalue reference that is returned and
//   cannot bind the operand (`reference_init_provably_ill_formed`, overload.h).
// The lowering asks the same of the bodies of instances that the program uses.
void validate_placeholders(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root);

// Why `return operand;` is ill-formed in a function with the return type `type`; false where that is not known.
bool returned_value_refused(const Node& type, const Node& operand, SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry, std::string& why);
