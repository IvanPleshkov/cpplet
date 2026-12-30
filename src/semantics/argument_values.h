#pragma once

#include "parser/ast.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Diagnostics;
namespace ir {
struct Module;
class ConstantEvaluator;
}

// `Grid<P::loop(4)>`, `Grid<p.next()>`, `Grid<q>` with a constant `q` that a function with statements makes: a template
// argument of class type whose value only the backend computes. Two of them are one argument when their values are equal
// ([temp.type]/2), and the pass that gives an argument its name runs before there is a scope
// (template_parameter_objects.h).
//
// So each such argument becomes a constant of its own, `inline constexpr P __object_argument_1 = P::loop(4);`, and the
// template argument is its name. As long as nothing is known of the values two that are not written in the same way count as
// different. At the end of the run the backend reads the constants. When two that had two names are equal, or two that had one name are not, what was
// made of them is wrong: the driver begins again from the source, as for the atoms of a constraint (constraint_values.h),
// and now equal ones have the name of the first of them. That run computes the values again; it is right when they
// divide the arguments in the same way.
namespace semantics {

struct NotedArgument {
    std::string_view variable;         // the constant, of the namespace `in`
    std::vector<std::string_view> in;
    std::string of_class;              // only the arguments of one class can be equal
    std::string look;                  // two that look the same are taken for equal as long as their values are not known
    const Node* user = nullptr;        // a function that names the constant, for a module of a few functions
    SourceLocation at{};
    std::uint32_t tu_index = 0;
    bool is_expression = false;        // nothing but the value tells it from another; a constant may keep its name
    std::size_t stands_for = 0;        // the argument whose name it has
};

// The arguments noted belong to one run of the pipeline, the values to the program. `note`: this run has a backend.
void forget_noted_arguments(bool note);
void forget_values_of_arguments();
bool notes_arguments();
// Notes the next argument, in the order of the source, and returns the one that it is equal to: itself, or one before it.
const NotedArgument* note_argument(NotedArgument a);
std::vector<const Node*> functions_of_noted_arguments();
// Reads the values in `module`. True when the names of this run do not fit them: another run is to follow. `last`: the
// module is the last one of the run, and an argument without a value that may be equal to another is an error.
bool compute_noted_arguments(ir::Module& module, ir::ConstantEvaluator& backend, Diagnostics* last);
// One whose value is another in each run, after the last of them.
std::optional<NotedArgument> argument_that_does_not_settle();

}  // namespace semantics
