// Six hash tables: what a class template with many members and flags costs, once for each of its instances.
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
struct A { int x; };
struct B1 { int y; };
int main() {
    std::unordered_map<std::string, int> a; std::unordered_map<int, std::string> b; std::unordered_map<const A*, std::vector<int>> c;
    std::unordered_map<std::string_view, const B1*> d; std::unordered_set<const A*> e; std::unordered_set<std::string> f;
    a["x"] = 1; b[2] = "y"; A q; c[&q].push_back(1); d.emplace("s", nullptr); e.insert(&q); f.insert("t");
    if (auto it = a.find("x"); it != a.end()) a.erase(it);
    for (auto& [k, v] : b) v += "z";
    if (e.count(&q) && f.count("t") && c.find(&q) != c.end() && d.contains("s")) return 0;
    return 1;
}
