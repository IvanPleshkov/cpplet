// template resolved at instantiation: dependent call, later overload visible via ADL? not for int -> only f(int) at definition
int f(int) { return 10; }
template<class T> int h(T x) { return f(x); }
int f(unsigned) { return 11; }
int main() { return h(1L); }
