int f(int) { return 1; }
int f_there() { return f(1L); }
int f(long);
int f(long) { return 2; }

namespace n { int g(int) { return 1; } }
int g_there() { return n::g(1L); }

struct A { int v; };
int h(double) { return 1; }
int h(...) { return 2; }
int h_there() { return h(A{5}); }

struct C { C(A) {} };
int k(C) { return 41; }
int k_there() { return k(A{1}); }

int t(double) { return 3; }
int t_there() { return t(1); }

struct D { D(A) {} };
int operator+(D, int b) { return b; }
int plus_there() { return A{3} + 5; }

int later(int) { return 1; }
int later_there() { return later(1L); }
int later(long);

int both(int) { return 1; }
int both(long);
int both_there() { return both(1) * 10 + both(1L); }
int both(long) { return 2; }

template <class T> struct V { T a, b; };
int w(const V<int>& v) { return v.a + v.b; }
int w(const V<long>&) { return 100; }
int p(int* a) { return *a; }
int p(int (&)[2]) { return 100; }
int q(int (*f)(int)) { return f(5); }
int q(int (*)(long)) { return 100; }
int same(int x = 3, const char* s = 0, double d = 1, int m = -2);
int same(int x, const char* s, double d, int m) { return s ? 0 : x + static_cast<int>(d) + m; }
int same_there() { return same(); }

// The name of the inner namespace is declared behind the call, which finds the function of this file.
namespace { char own(int) { return 4; } }
namespace inner { int use() { return own(0); } int own = 3; }
int own_there() { return inner::use() + inner::own; }
