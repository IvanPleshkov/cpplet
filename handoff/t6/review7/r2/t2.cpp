// non-dependent call in a template
int f(int) { return 10; }
template<class T> int h(T) { long x = 1; return f(x); }
int f(unsigned) { return 11; }
int main() { return h(1); }
