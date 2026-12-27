// A small report written with <format>.
#include <format>
#include <iostream>
#include <string>
#include <vector>
struct Row { std::string name; double price; int count; };
int main() {
    const std::vector<Row> rows{{"pear", 1.25, 3}, {"fig", 0.5, 12}};
    double total = 0;
    for (const Row& r : rows) {
        std::cout << std::format("{:<8}|{:>8.2f}|{:04}\n", r.name, r.price, r.count);
        total += r.price * r.count;
    }
    std::cout << std::format("total {:.2f} of {} rows\n", total, rows.size());
}
