// C++26 reflection: read names from declarations, with no macros.
#include <iostream>
#include <meta>

struct Planet {
    int moons;
    double radius_km;
    bool rings;
};

enum class Color { red, green, blue };

int main() {
    std::cout << "Planet has "
              << std::meta::nonstatic_data_members_count(^^Planet) << " fields:";
    template for (auto m : std::meta::nonstatic_data_members_of(^^Planet)) {
        std::cout << ' ' << std::meta::identifier_of(m);
    }

    std::cout << "\nColor is one of:";
    template for (auto e : std::meta::enumerators_of(^^Color)) {
        std::cout << ' ' << std::meta::identifier_of(e);
    }
    std::cout << '\n';
}
