struct B { virtual int g(double) { return 3; } virtual ~B() {} };
struct D : B { int g(_Float64) { return 4; } };
int main() { D d; B& b = d; return b.g(1.0) == 3 ? 42 : 50; }
