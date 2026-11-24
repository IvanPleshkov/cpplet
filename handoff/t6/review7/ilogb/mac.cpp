#include <cmath>
#include <climits>
int main() {
#if defined(__aarch64__)
    if (FP_ILOGB0 != -INT_MAX || FP_ILOGBNAN != INT_MAX) return 50;
#else
    if (FP_ILOGB0 != INT_MIN || FP_ILOGBNAN != INT_MIN) return 50;
#endif
    if (std::ilogb(0.0) != FP_ILOGB0 || std::ilogb(std::nan("")) != FP_ILOGBNAN) return 51;
    return 42;
}
