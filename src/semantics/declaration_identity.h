#pragma once

#include "parser/ast.h"

#include <string_view>
#include <unordered_map>
#include <vector>

class SymbolTable;
struct Scope;

// When do two declarations declare one entity? The trees are compared as they are written, a parameter of one with
// the parameter at the same place of the other ([temp.over.link]/5-7), and never by deduction. scope_builder.cpp asks
// it to join the declarations of one entity, validate_redeclarations.cpp to find the second definition of one.

// The trees `a` and `b`, where `a_names[i]` is the name in `a` of what `b_names[i]` names in `b`.
bool spec_trees_equivalent(const Node* a, const Node* b, const std::vector<std::string_view>& a_names,
                           const std::vector<std::string_view>& b_names);

// Writes the types in `type` for the aliases that name them, looked up from `scope`.
void normalize_template_signature_type(NodePtr& type, SymbolTable& st, const Scope* scope);

// Do two trees with the same spelling name different entities? `parameters` are the names that need no lookup.
bool names_differ(const Node* a, const Scope* a_scope, const Node* b, const Scope* b_scope, SymbolTable& st,
                  const std::vector<std::string_view>& parameters, int depth = 0);

// #2363: false where the parameter lists of two declarations of one template certainly differ.
bool template_parameter_lists_match(const Node& old, const Node& fresh, SymbolTable& st, const Scope* old_scope,
                                    const Scope* new_scope,
                                    std::unordered_map<std::string_view, std::string_view> renamed = {});

// A declaration in a namespace or a class: `node` is the declaration without its specifiers, `head` the
// `template <…>` around it or null, `scope` where its names are looked up. For a member of a class template
// `class_head` is that of the class, in `template <class A> void S<A>::f(A) {}` the one that stands before the
// definition: two members of one class are compared with its parameters by their place.
struct WrittenDeclaration {
    const Node* node = nullptr;
    const Node* head = nullptr;
    const Scope* scope = nullptr;
    const Node* class_head = nullptr;
};

// The parameter list of the function that `fn` declares, null for a destructor.
const Node* parameter_list_of(const Node& fn);

// Have two functions of one name the same template-head, parameter types and trailing requires-clause
// ([over.load]/2)? For two templates the return types are compared too ([temp.over.link]/6). The qualifiers of
// members are for the caller. False where the trees do not prove it.
bool functions_have_one_signature(const WrittenDeclaration& a, const WrittenDeclaration& b, SymbolTable& st);

// Have two functions certainly not the same parameters, or is only one of them a template?
bool parameters_certainly_differ(const WrittenDeclaration& a, const WrittenDeclaration& b, SymbolTable& st);

// Are `a` and `b`, written in the declarations `at_a` and `at_b`, certainly two different types? False for a type
// that is no name of a class, an enumeration or a parameter and is not made of those and built-in types.
bool types_certainly_differ(const Node& a, const WrittenDeclaration& at_a, const Node& b,
                            const WrittenDeclaration& at_b, SymbolTable& st);

// Is `type`, written in the declaration `at`, certainly the type of an object: no function type, and no name of one?
bool certainly_type_of_object(const Node& type, const WrittenDeclaration& at, SymbolTable& st);
