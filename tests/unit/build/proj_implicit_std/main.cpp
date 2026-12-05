#include <string>
std::string greet();
int main() { return greet().size() == 5 ? 42 : 50; }   // 50: wrong greeting
