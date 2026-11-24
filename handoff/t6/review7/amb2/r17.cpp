// catch parameter shadows
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
int main() { try { throw 1; } catch (int x) { return f(x); } }
