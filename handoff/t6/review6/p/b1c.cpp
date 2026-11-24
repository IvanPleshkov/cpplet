#include "pr.h"
#include <limits>
#include <type_traits>
#include <typeinfo>
int main() {
  PS("lim f32"); PI(std::numeric_limits<_Float32>::digits); PD(std::numeric_limits<_Float32>::max()); PE();
  PS("lim f64"); PI(std::numeric_limits<_Float64>::digits); PE();
  PS("lim f128"); PI(std::numeric_limits<_Float128>::digits); PE();
  PS("is_floating"); PI(std::is_floating_point_v<_Float32>); PI(std::is_floating_point_v<_Float64>); PI(std::is_floating_point_v<_Float128>); PE();
  PS("is_arith"); PI(std::is_arithmetic_v<_Float32>); PI(std::is_scalar_v<_Float64>); PE();
  PS("same"); PI((std::is_same_v<_Float32, float>)); PE();
  PS("typeid"); PI(typeid(_Float32) == typeid(float)); PI(typeid(_Float64) == typeid(double)); PE();
  PS("common"); PI((std::is_same_v<std::common_type_t<_Float32, float>, float>)); PI((std::is_same_v<std::common_type_t<_Float32, float>, _Float32>)); PE();
  PS("signed"); PI(std::is_signed_v<_Float32>); PE();
  return 42;
}
