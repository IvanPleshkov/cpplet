// Builder TU for the F2 std-sharing tests (--program, #711): constructs
// a std::vector<int> that a DIFFERENT TU's main consumes across the TU
// boundary, plus a std::string factory. Both TUs include <vector> and
// <string>, so the entire std/ surface lands in both parse trees and
// the link merge must dedup it at scale.
#include <vector>
#include <string>

std::vector<int> build_values() {
    std::vector<int> v;
    v.push_back(3);
    v.push_back(4);
    v.push_back(5);
    return v;
}

std::string label() { return std::string("ok!"); }
