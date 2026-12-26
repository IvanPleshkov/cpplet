#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// A class is complete behind its `}`. Inside of the body it counts as complete only in the
// body of a function, a default argument, a noexcept-specifier and a default member initializer
// ([class.mem.general]/7), and these are read after the class. So everywhere else in the body
//
//   * a member function that has its body in the class is not defined yet, and no constant
//     expression can call it ([expr.const]/5.3):
//         struct R { static constexpr int f() { return 3; }  int a[f()]; };
//   * there is no object of the class, and no `sizeof` it:
//         struct R { int k;  static inline R* p = new R{3}; };
//   * another specialization of the class template around has no members, nor can it be
//     instantiated:
//         template <class T> struct R { static constexpr int a = 7, w = R<long>::a; };
//
// The initializer of a static member of a class TEMPLATE is instantiated when it is used
// ([temp.inst]/3), when the class is complete: of a template only the last item is reported.
// Reported is what is proven: a name that the ordinary lookup finds, in a part of the
// expression that is evaluated for certain.
void validate_class_completeness(SymbolTable& st, Diagnostics& diag, const Node& root);
