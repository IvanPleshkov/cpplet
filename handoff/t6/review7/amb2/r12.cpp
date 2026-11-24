// structured binding name as argument
#include <utility>
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; std::pair<int,int> p{1,2}; auto [x2, y] = p; { auto [x, z] = p; return f(x); } }
