// pointer -> bool really is worse: valid
int f(bool) { return 11; }
int f(const void*) { return 10; }
int main() { int x = 0; return f(&x); }
