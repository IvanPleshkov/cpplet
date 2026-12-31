#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// One name, one entity ([basic.scope.scope], [class.mem.general]/5, [basic.def.odr]/1): tells
//   - a second declaration of a member of a class: `struct S { int x; int x; int f(int); int f(int); };`
//   - a second definition of a function or a variable in a namespace, templates included,
//   - a definition of a member outside of its class that is the second one, or that no declaration in the class matches,
//   - a name for two kinds of entities, `int f(); int f = 3;`, and an alias for two types,
//   - two parameters, template parameters or enumerators with one name.
// Blocks are for `validate_redefinitions`. Silent where the trees do not prove that two functions have the same
// signature (declaration_identity.h). Runs on the scopes that `build_scopes` made, before names are resolved.
void validate_redeclarations(SymbolTable& st, Diagnostics& diag, Node& root);
