#include <string>
#include <iostream>

int main() {
    std::string b = "multi-input stress";
    std::string h = b.substr(0, 5);
    int cmp = (int)(b.substr(6, 5) == std::string("input"));
    std::cout << "Y: len=" << (int)b.size() << " find=" << (int)b.find("input")
              << " head=" << (int)h.size() << " cmp=" << cmp << "\n";
    return 0;
}
