#pragma once
struct Tab { int n; };
struct Nod { int k; };
template <class T> int hooked(T t) { return hook(t); }
template <class F> int call(F f) { return f(1); }
inline int twice(Tab t) { return 2 * t.n; }
int first(int form);
int second(int form);
