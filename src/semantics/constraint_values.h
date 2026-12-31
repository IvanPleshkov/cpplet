#pragma once

#include "semantics/substitute.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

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
//
// The value of one may hang on the choice that another made, `requires (f(c<sizeof(T)>()) == 4)`, and what the
// function returned while that was a guess is no fact. So a value is an assumption of the next run: that run asks for
// the function of each atom that it has used, too, and computes it at its end. When all of them have the values that
// the run has assumed, it is right. If not, the new values are the assumption of one more.
namespace semantics {

// The atoms noted belong to one run of the pipeline, the values to the program. `note`: this run has a backend.
void forget_noted_atoms(bool note);
void forget_values_of_atoms();
// Is `atom` satisfied for these arguments, as this run assumes it? Null when nothing is known.
std::optional<bool> known_value_of_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                        SymbolTable& st, const Scope* scope, bool of_closures = false);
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
std::string key_of_question(const AtomQuestion& a);
// Notes `atom`. False when the backend will not have its value, or has none for it. `of_closures`: only the backend can
// answer, whatever is found here.
bool note_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st,
               const Scope* scope, bool of_closures = false);
// While one lives none is noted that is not known: a template argument is read as the condition that it may be, `tuple_element<I, T>`.
struct NotingNoAtoms {
    NotingNoAtoms();
    ~NotingNoAtoms();
    NotingNoAtoms(const NotingNoAtoms&) = delete;
    NotingNoAtoms& operator=(const NotingNoAtoms&) = delete;
};
// While one lives the condition of an `explicit` or a `noexcept`, `condition`, is asked as a constraint is. Who asks has
// `condition_with_all_templates` as a second answer, so an atom of it that no constraint asks waits for the backend only
// without that.
struct AskingForACondition {
    explicit AskingForACondition(const Node& condition);
    ~AskingForACondition();
    AskingForACondition(const AskingForACondition&) = delete;
    AskingForACondition& operator=(const AskingForACondition&) = delete;
private:
    const Node* outer_;
};
// Asks for the function of each atom noted that has none. True when one is new.
bool request_functions_of_noted_atoms(SymbolTable& st);
// Runs those that `module` has. True when a value is not what the run has assumed: what was chosen is to be chosen
// again. In a module before the last of a run only an atom that nothing was known of is worth that, once it has a value.
// `OfRejected`: the tree has errors, and `module` only the functions of the atoms (`functions_of_noted_atoms`). An atom
// that has no value there keeps the one that it has.
enum class AtomModule { First, Last, OfRejected };
bool compute_noted_atoms(SymbolTable& st, ir::Module& module, ir::ConstantEvaluator& backend, AtomModule which);
std::vector<const Node*> functions_of_noted_atoms(SymbolTable& st);
// Is `f` one of these functions?
bool is_function_of_an_atom(const Node& f);
// Is there one with a value that `module` could not say yet: the lowering met something in it that nothing had asked for?
bool waits_for_a_noted_atom(SymbolTable& st, const ir::Module& module);
// One whose value is another in each run, after the last of them: `requires (f<T>() == 0)` that decides which `f` it is.
struct UnsettledAtom {
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::uint32_t tu_index = 0;
};
std::optional<UnsettledAtom> atom_that_does_not_settle();
// Was the function of an atom asked for? Another run follows then, and what this one says is not final.
bool has_noted_atoms();

}  // namespace semantics
