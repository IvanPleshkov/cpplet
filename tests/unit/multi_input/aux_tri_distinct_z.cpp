#include <map>
#include <set>
#include <numeric>
#include <vector>
#include <iostream>

int main() {
    std::map<int, int> m;
    for (int i = 1; i <= 6; ++i) m[i] = i * i;
    std::set<int> odd;
    for (const auto& kv : m) {
        if (kv.second % 2 == 1) odd.insert(kv.second);
    }
    std::vector<int> v;
    for (int x : odd) v.push_back(x);
    int total = std::accumulate(v.begin(), v.end(), 0);
    std::cout << "Z: m=" << m.size() << " odd=" << odd.size()
              << " total=" << total << "\n";
    return 0;
}
