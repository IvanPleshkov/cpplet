enum E { A };
int operator+(E, int) { return 10; }
int operator+(E, unsigned) { return 11; }
int main() { short x = 1; return operator+(A, x); }
