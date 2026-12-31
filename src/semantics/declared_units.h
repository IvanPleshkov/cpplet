#pragma once

class Diagnostics;
class SymbolTable;

// `--program` merges the declarations of every translation unit into one tree of scopes. A function that one unit
// declares is found in another one only through a declaration that is written there ([basic.link]/9), and only behind
// it: `int f(int) { return 1; } int g() { return f(1L); } int f(long);` calls `f(int)`, whatever another unit declares.
//
// Gives each function of a namespace that has overloads from several units the units that declare it, and where
// (`Declaration::ns_name_tus` and `units`). Two lists of parameters that are not certainly different count as those of
// one function. To be called when the scopes are built, while the symbol table knows which copies the merge dropped.
//
// A default argument is one of the unit that writes it ([dcl.fct.default]/4), and the function has one place for it here:
// two units with two different ones are an error.
void separate_functions_by_unit(SymbolTable& st, Diagnostics& diagnostics);
