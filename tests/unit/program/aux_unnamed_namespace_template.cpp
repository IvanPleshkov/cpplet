namespace {
template <class T> struct W { T t; };
template <class T> struct Stack { T top{}; explicit Stack(T t) : top(t) {} };
template <class T, class U> struct Both { T a; U b; };
template <class T> Both(T) -> Both<T, long>;
struct Plain { int p = 7; };
}
int of_the_file_with_templates() {
  W<int> w{42}; W x{1L}; Stack s(3); Both<int, char> b{1, 'c'}; Both c{1}; Plain p;
  return w.t == 42 && sizeof x.t == sizeof(long) && s.top == 3 && b.b == 'c' && sizeof c.b == sizeof(long) && p.p == 7 ? 42 : 60;
}
