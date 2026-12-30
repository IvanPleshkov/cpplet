#pragma once

struct Node;
class SymbolTable;

// AST pass — a template parameter of class type ([temp.param]/8), `template<FixedString S> struct Field;`.
// An argument made of literals (`Field<"id">`, `Grid<Size{3, 4}>`), or the name of a constant that is,
// becomes the name of a constant object of the namespace around the use, `inline constexpr
// FixedString <name> = "id";`, one for each value in the program: the template parameter object. So
// `Grid<gs>` and `Grid<Size(3, 0x4)>` are one class ([temp.type]/1).
//
// The value of `P::loop(4)`, of `p.next()` or of a constant made by one of them only the backend computes. Such an argument
// becomes a constant of the namespace, too, and which of them are equal is found out at the end of the run
// (argument_values.h). It has to mean there what it means in its place: a constant of a block goes with it, the name of a
// member of a class or a using-directive in the function keeps it where it is. Then, and for a value with a template
// parameter in it, a constant is an argument by its name and an expression stays as written. Where that is not enough, the
// pass throws a std::runtime_error with the place: for a value that is not known, and for a class with two arguments that
// may or may not be equal. What it takes for granted: a constructor gives different objects for different literals.
//
// For `template<auto C>` the class is the one that the argument names, `S<Less{}>`: the same objects, but
// an argument of a class that is not known stays as written. A lambda expression without captures,
// `S<[](int a, int b) { return a < b; }>`, gets an object of its own.
//
// `"id"_name` with a literal operator template of such a parameter is `operator""_name<"id">()`
// ([lex.ext]/5).
//
// Runs before the scopes are built.
void name_template_parameter_objects(SymbolTable& st, Node& root);
