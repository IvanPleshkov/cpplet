int k(_Float64) { return 1; }
int k(long double) { return 2; }
int main() { float c = 1; return k(c); }
