enum class E : unsigned char { a = 1 };
enum U : short { u = 1 };
int f(int) { return 10; }
int f(short) { return 11; }
int main() { U x = u; return f(x); }
