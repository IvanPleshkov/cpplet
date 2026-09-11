// Shared header for the #1395 two-TU test: the overload set that used
// to vanish from BOTH translation units (the declaration itself failed
// to parse, so the ODR merge had nothing to merge).
#pragma once

template <class T> struct S1395 { int tag; };

int pick1395(S1395<int(*)(int)>& s);
int pick1395(S1395<int(*)(long)>& s);
