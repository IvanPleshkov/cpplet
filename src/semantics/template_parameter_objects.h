#pragma once

struct Node;
class SymbolTable;

// AST pass — a template parameter of class type ([temp.param]/8), `template<FixedString S> struct Field;`.
// An argument written as a value (`Field<"id">`, `Field<Color{1, 2}>`) becomes the name of a constant
// object of the namespace around the use, `inline constexpr FixedString <name> = "id";`, one for each
// value in the program: the template parameter object. An argument that names a constant already works.
//
// `"id"_name` with a literal operator template of such a parameter is `operator""_name<"id">()`
// ([lex.ext]/5).
//
// Runs before the scopes are built and reads names only, so a value that names something declared in a
// function, a class or a template stays as written.
void name_template_parameter_objects(SymbolTable& st, Node& root);
