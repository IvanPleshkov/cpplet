// A pipeline of views.
#include <ranges>
#include <vector>
int main() {
    std::vector<int> v{5, 2, 8, 1, 9, 4};
    int n = 0;
    for (int x : v | std::views::filter([](int i) { return i % 2 == 0; }) | std::views::transform([](int i) { return i * i; }))
        n += x;
    return n == 4 + 64 + 16 ? 0 : 1;
}
