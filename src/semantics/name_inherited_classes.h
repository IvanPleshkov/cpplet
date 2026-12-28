#pragma once

struct Node;
class SymbolTable;

// In a class derived from `Self<int>` the name `Self` is that of the base ([temp.local]/1). As a template argument,
// `f<Self>()`, `Box<Self>`, it becomes `Self<int>` here: with the name of the template for an argument, two classes
// derived from `Self<int>` and from `Self<char>` would share one instance. Runs once, when names have their declarations.
void name_inherited_classes(SymbolTable& st, Node& root);
