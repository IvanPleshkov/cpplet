#pragma once

#include "semantics/substitute.h"

#include <optional>

struct Node;
struct Scope;
class SymbolTable;

namespace ir {
struct Module;
class ConstantEvaluator;
}

// An atom of a constraint that the constant folder has no value for, `requires (std::max({sizeof(T)...}) == 8)`, is
// an ordinary constant expression once its parameters are replaced. The folder answers while the instances are
// made, the backend only when there is a module to run. So such an atom is noted with its arguments; when nothing
// else is left to do a function is made that returns it, `template <class T> constexpr bool __constraint_1() { return
// (the atom); }`, an instance of that is resolved and lowered with the others and the backend runs it. What was
// chosen meanwhile is a guess that types and instances hang on. So the driver begins again from the source, and
// this time the atom has a value whenever it is asked. It is found by its place, its text and its arguments, for
// no node of the first run is left.
namespace semantics {

// The atoms noted belong to one run of the pipeline, the values to the program. `note`: this run may be followed by
// another.
void forget_noted_atoms(bool note);
void forget_values_of_atoms();
// Is `atom` satisfied for these arguments, as the backend has computed it? Null when it has not.
std::optional<bool> known_value_of_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                        const Scope* scope);
// Has the backend been asked for it, and found no value?
bool is_atom_without_value(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, const Scope* scope);
// An atom with its arguments, asked in `scope`. Are two of them one question?
struct AtomQuestion {
    const Node& atom;
    const SubstitutionMap& mapping;
    const SubstitutionPackMap& packs;
    const Scope* scope;
};
bool is_one_question(const AtomQuestion& a, const AtomQuestion& b);
// Notes `atom`. False when the backend will not have its value, or has none for it. `of_closures`: only the backend can
// answer, whatever is found here.
bool note_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st,
               const Scope* scope, bool of_closures = false);
// While one lives none is noted: a template argument is read as the condition that it may be, `tuple_element<I, T>`.
struct NotingNoAtoms {
    NotingNoAtoms();
    ~NotingNoAtoms();
    NotingNoAtoms(const NotingNoAtoms&) = delete;
    NotingNoAtoms& operator=(const NotingNoAtoms&) = delete;
};
// Asks for the function of each atom that is still without a value. True when one is new.
bool request_functions_of_noted_atoms(SymbolTable& st);
// Runs those that `module` has. True when one was asked for: what was chosen without it is to be chosen again.
bool compute_noted_atoms(SymbolTable& st, ir::Module& module, ir::ConstantEvaluator& backend);
// Was the function of an atom asked for? Another run follows then, and what this one says is not final.
bool has_noted_atoms();

}  // namespace semantics
