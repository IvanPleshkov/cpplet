// TU 2 of the #2886 two-TU test: the `type_info` objects of `S`, `int`
// and `T` as this translation unit's `typeid` names them.
#include <typeinfo>
struct S { int v; };
struct T { long w; };
const std::type_info& ti_S() { return typeid(S); }
const std::type_info& ti_int() { return typeid(int); }
const std::type_info& ti_T() { return typeid(T); }
