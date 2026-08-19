// Input B of the #291 tri-compile harness (see tri_execute_std.in).
// A different template workload between the two runs of A. NOT a .in
// file, so the suite never runs it as its own test.

#include <vector>
#include <iostream>

template <typename T>
struct Box {
    T v;
    T get() const { return v; }
};

int main() {
    std::vector<int> d;
    d.push_back(15);
    d.push_back(25);
    Box<int> bi{7};
    Box<long> bl{100};
    int a = bi.get();
    long c = bl.get() + d[0] + d[1];
    std::cout << "B: " << a << " " << c << "\n";
    return 0;
}
