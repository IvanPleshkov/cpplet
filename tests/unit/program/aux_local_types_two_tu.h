#pragma once
template<class T> inline int id(T) { static int n = 0; return ++n; }
inline int shared() { struct L {}; return id(L{}); }
int other();
