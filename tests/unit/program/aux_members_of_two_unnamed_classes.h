#pragma once
template <class T> int get() { return T::d * 10 + T::e; }
template <class F> struct Box { F f; int run(int x) { F* p = &f; return p->v(x) + F::s(x) + f.g(x); } };
