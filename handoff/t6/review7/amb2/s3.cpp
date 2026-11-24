struct S { int v; S(int) : v(10) {} S(double) : v(11) {} };
int main() { float x = 1; return S(x).v; }
