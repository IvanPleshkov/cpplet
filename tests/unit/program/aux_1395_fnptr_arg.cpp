// TU 2 of the #1395 two-TU test: defines the overloads whose parameter
// types differ ONLY in a function-pointer template argument.
#include "aux_1395_fnptr_arg.h"

int pick1395(S1395<int(*)(int)>& s) { return s.tag + 1; }
int pick1395(S1395<int(*)(long)>& s) { return s.tag + 2; }
