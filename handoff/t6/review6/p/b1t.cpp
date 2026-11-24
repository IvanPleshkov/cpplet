#include <typeinfo>
int main() {
  if (typeid(_Float32) == typeid(float)) return 50;
  if (typeid(_Float64) == typeid(double)) return 51;
  if (typeid(1.0f32) == typeid(1.0f)) return 52;
  return 42;
}
