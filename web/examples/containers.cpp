#include <algorithm>
#include <iostream>
#include <map>
#include <string>
#include <vector>

int main() {
    std::vector<std::string> words{"pear", "fig", "apple", "fig", "pear", "fig"};

    std::map<std::string, int> count;
    for (const auto& w : words) ++count[w];

    std::vector<std::pair<std::string, int>> rows(count.begin(), count.end());
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    for (const auto& [word, n] : rows) std::cout << n << "  " << word << '\n';
}
