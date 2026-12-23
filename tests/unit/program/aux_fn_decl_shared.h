#pragma once
int f_shared(long);
int f_shared(long, int b, int c = 3);
template <class T> int t_shared(T);
inline int g_shared(long) { return 4; }
int other();
