// Second TU for member_template_decltype_class_arg_two_tu (#1283 gap 4h).
#include "aux_1283_member_template_decltype.h"

int aux_use() {
    int i = 0;
    alloc<decltype(i)> a{0, 5};
    return traits<alloc<decltype(i)>>::one(a, 2);   // 7
}
