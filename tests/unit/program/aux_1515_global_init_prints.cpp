// TU 1 of tests/unit/program/two_tu_global_init_prints (#1515): a
// namespace-scope initializer that prints through `std::cout`, which
// must already be constructed ([ios.init]) — `<iostream>`'s objects are
// declared before this variable in this TU.
#include <iostream>
#include <ostream>

static int print_tu1() {
    std::cout << "tu1 init " << 1 << '\n';
    return 7;
}
int g_tu1_1515 = print_tu1();

void tu1_emit(std::ostream& os) { os << "tu1 emit\n"; }
