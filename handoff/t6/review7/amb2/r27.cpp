// typedef-named variable: long via alias - pass bails? sanity
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { const int x = 1; return f(x); }
