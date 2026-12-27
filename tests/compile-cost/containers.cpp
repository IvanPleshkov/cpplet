// The usual containers, strings and algorithms.
#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>
struct Item { std::string name; int count; };
int main() {
    std::vector<Item> items{{"pear", 3}, {"fig", 7}, {"apple", 1}};
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
    std::map<std::string, int> totals;
    for (const Item& i : items) totals[i.name.substr(0, 1)] += i.count;
    auto best = std::max_element(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.count < b.count; });
    auto shared = std::make_shared<Item>(*best);
    for (const auto& [name, count] : totals) std::cout << name << '=' << count << '\n';
    std::cout << shared->name << ' ' << shared->count << '\n';
}
