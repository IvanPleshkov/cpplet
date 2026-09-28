// aux TU of conditional_class_arm_composite_type_two_tu: it comes FIRST
// on the command line, and its copy-initialisation of a string_view from
// a string literal materialises `basic_string_view(R&&)` with
// R = const char(&)[3] — the explicit constructor template's
// specialisation whose lost `explicit` broke the other TU.
#include <string_view>

int aux_len(std::string_view w) {
    std::string_view pfx = "ab";
    return w.substr(0, pfx.size()) == pfx ? 1 : 0;
}
