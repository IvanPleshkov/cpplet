// TU 1 of alias_template_dependent_default_two_tu (#1341): reaches the
// SAME `Counter<char>` through the alias written WITHOUT the default.
#include "aux_1341_alias_dependent_default.h"

int tu1_bump() { return Counter<first_t<char, char>>::bump(); }
