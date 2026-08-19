// Third TU for the F2 three-TU test (--program, #711): consumes the
// builder TU's vector itself, so the call chain crosses two TU
// boundaries (main -> scaled_sum -> build_values). Sum of {3,4,5}
// scaled by `factor`.
#include <vector>
#include <string>

std::vector<int> build_values();

int scaled_sum(int factor) {
    std::vector<int> v = build_values();
    int sum = 0;
    for (std::size_t i = 0; i < v.size(); ++i) sum += v[i] * factor;
    return sum;
}
