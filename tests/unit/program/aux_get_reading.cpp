struct Other { int v; int get() const { return v; } };
#include "aux_get_reading.h"

int elsewhere(int a, int b) {
    const Pair p{a, b};
    Of<0> none = 0;
    if constexpr (First<1>) none = Other{0}.get();
    return By<0>::run(p) + by_body<1>(p) + by_signature<1>(p) + declared<0>(p) + value<1> + plain(p) + none;
}
