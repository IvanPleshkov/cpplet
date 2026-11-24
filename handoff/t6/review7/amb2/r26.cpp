// nested function template body excluded; but a member of class nested in template? non-template class member of a class template
int f(int) { return 10; }
int f(unsigned) { return 11; }
template<class T> struct W { long x = 1; int m() { return 0; } };
int main() { int x = 1; return f(x); }
